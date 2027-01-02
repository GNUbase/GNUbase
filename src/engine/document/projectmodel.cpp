// SPDX-License-Identifier: GPL-3.0-or-later
#include "engine/document/projectmodel.h"

#include "engine/audio/externalinstruments.h"
#include "engine/audiofile/audiofile.h"
#include "engine/audiofile/file.h"
#include "engine/audiofile/resampler.h"
#include "engine/audiofile/videoinfo.h"
#include "engine/dawproject/dawproject.h"
#include "engine/document/admstructure.h"
#include "engine/document/audiofunctions.h"
#include "engine/document/audioquantize.h"
#include "engine/document/automationtrim.h"
#include "engine/document/automationwrite.h"
#include "engine/document/bounce.h"
#include "engine/document/channelsettings.h"
#include "engine/document/chordpads.h"
#include "engine/document/chordtrack.h"
#include "engine/document/drumtrack.h"
#include "engine/document/editors.h"
#include "engine/document/exportqueue.h"
#include "engine/document/extensions.h"
#include "engine/document/folderparts.h"
#include "engine/document/harmonyvoices.h"
#include "engine/document/hitpoints.h"
#include "engine/document/lanes.h"
#include "engine/document/latencycommands.h"
#include "engine/document/layered.h"
#include "engine/document/linkgroups.h"
#include "engine/document/mixdownresult.h"
#include "engine/document/mixerviews.h"
#include "engine/document/modulators.h"
#include "engine/document/offlineprocessing.h"
#include "engine/document/pitchsegments.h"
#include "engine/document/projectrules.h"
#include "engine/document/renderinplace.h"
#include "engine/document/sampleeditor.h"
#include "engine/document/samplertrack.h"
#include "engine/document/serialize.h"
#include "engine/document/stripparameters.h"
#include "engine/document/strippresets.h"
#include "engine/document/timewarp.h"
#include "engine/document/trackpresets.h"
#include "engine/document/trackversions.h"
#include "engine/document/trackvisibility.h"
#include "engine/document/volumecurves.h"
#include "engine/document/warp.h"
#include "engine/document/workspaces.h"
#include "engine/dsp/dsp.h"
#include "engine/dsp/timestretch.h"
#include "engine/graph/graph.h"
#include "engine/jobs/jobs.h"
#include "engine/media/backup.h"
#include "engine/metronome/metronomecommands.h"
#include "engine/metronome/patternlibrary.h"
#include "engine/midi/articulationmaps.h"
#include "engine/midi/controllerlanes.h"
#include "engine/midi/drummaps.h"
#include "engine/midi/dynamics.h"
#include "engine/midi/functioncommands.h"
#include "engine/midi/hermode.h"
#include "engine/midi/logicalcommands.h"
#include "engine/midi/patterns.h"
#include "engine/midi/quantizecommands.h"
#include "engine/midifile/smf.h"
#include "engine/plugins/hostmanager.h"
#include "engine/plugins/pluginmanager.h"
#include "engine/processors/builtin.h"
#include "engine/processors/midieffects.h"
#include "engine/settings/store.h"
#include "platform/files.h"
#include "platform/log.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <cmath>
#include <ctime>
#include <filesystem>
#include <functional>
#include <initializer_list>
#include <iterator>
#include <map>
#include <memory>
#include <optional>
#include <random>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <system_error>
#include <tuple>
#include <utility>
#include <vector>

namespace gnubase::engine
{
	namespace
	{
		// Names in commands and events.

		struct TrackTypeName
		{
			TrackType type;
			const char* name;
			const char* defaultName; // new tracks are called "<defaultName> 01", "<defaultName> 02" and so on
		};

		constexpr TrackTypeName g_trackTypes[] = {
			{TrackType::Audio, "audio", "Audio"},
			{TrackType::Instrument, "instrument", "Instrument"},
			{TrackType::RackInstrument, "rackInstrument", "Rack Instrument"},
			{TrackType::Midi, "midi", "MIDI"},
			{TrackType::Folder, "folder", "Folder"},
			{TrackType::Group, "group", "Group"},
			{TrackType::Effect, "effect", "FX"},
			{TrackType::Marker, "marker", "Marker"},
			{TrackType::Ruler, "ruler", "Ruler"},
			{TrackType::Tempo, "tempo", "Tempo"},
			{TrackType::Signature, "signature", "Signature"},
			{TrackType::Vca, "vca", "VCA"},
			{TrackType::Arranger, "arranger", "Arranger"},
			{TrackType::Transpose, "transpose", "Transpose"},
			{TrackType::Chord, "chord", "Chord"},
			{TrackType::Video, "video", "Video"},
		};

		const TrackTypeName& trackTypeEntry(TrackType type)
		{
			for (const TrackTypeName& entry : g_trackTypes)
				if (entry.type == type)
					return entry;
			return g_trackTypes[0]; // not reached: every type is in the table
		}

		// The schema only lets names from the table through.
		TrackType trackType(const std::string& name)
		{
			for (const TrackTypeName& entry : g_trackTypes)
				if (entry.name == name)
					return entry.type;
			throw CommandError("unknown track type " + name);
		}

		// What media.add reads from the file unless all of them are given.
		constexpr std::array<const char*, 3> g_mediaProperties{"sampleRate", "channels", "length"};

		Json graphToJson(const graph::GraphDesc& graph)
		{
			Json nodes = Json::array();
			for (const graph::NodeDesc& node : graph.nodes)
				nodes.push_back({{"kind", graph::toString(node.kind)}, {"object", node.object},
					{"format", formatName(node.format)}, {"channels", channelCount(node.format)},
					{"output", formatName(node.output == ChannelFormat::None ? node.format : node.output)},
					{"audioInputs", Json::array()}, {"sideChainInputs", Json::array()},
					{"eventInputs", Json::array()}});
			// Main inputs in ascending order, the order a node sums them in. A side-chain connection has its input's
			// index in port, so it is listed apart from the audio as such, by input and source.
			std::vector<std::vector<int>> inputs(graph.nodes.size());
			std::vector<std::vector<std::pair<int, int>>> sideChains(graph.nodes.size());
			for (const graph::Connection& connection : graph.audio)
			{
				const auto to = static_cast<size_t>(connection.to);
				if (connection.port < 0)
					inputs[to].push_back(connection.from);
				else
					sideChains[to].emplace_back(connection.port, connection.from);
			}
			for (size_t i = 0; i < inputs.size(); ++i)
			{
				std::sort(inputs[i].begin(), inputs[i].end());
				nodes[i]["audioInputs"] = inputs[i];
				std::sort(sideChains[i].begin(), sideChains[i].end());
				for (const auto& [input, from] : sideChains[i])
					nodes[i]["sideChainInputs"].push_back({{"input", input}, {"from", from}});
			}
			for (const graph::Connection& connection : graph.events)
				nodes[static_cast<size_t>(connection.to)]["eventInputs"].push_back(connection.from);
			for (Json& node : nodes)
				std::sort(node["eventInputs"].begin(), node["eventInputs"].end());
			return {{"nodes", std::move(nodes)}, {"order", graph::processingOrder(graph)}};
		}

		// Schemas.

		Json objectSchema(Json properties, const std::vector<std::string>& required = {})
		{
			return {{"type", "object"}, {"properties", std::move(properties)}, {"required", required},
				{"additionalProperties", false}};
		}

		Json resultSchema(const std::vector<std::string>& objects)
		{
			Json properties = Json::object();
			for (const std::string& name : objects)
				properties[name] = {{"type", "object"}};
			return {{"type", "object"}, {"properties", properties}, {"required", objects}};
		}

		Json enumSchema(const std::vector<std::string>& values)
		{
			return {{"type", "string"}, {"enum", values}};
		}

		Json arraySchema(Json items)
		{
			return {{"type", "array"}, {"items", std::move(items)}};
		}

		// channel.set and bus.set's pre, eq and strip, and channel.set's surround, with each field's type and range
		// (docs/features/channel-strip.md, docs/features/surround.md).
		std::array<Json, 4> sectionSchemas()
		{
			const Json on = {{"type", "boolean"}};
			const auto range = [](double low, double high)
			{ return Json{{"type", "number"}, {"minimum", low}, {"maximum", high}}; };
			const auto cut = [&](double low)
			{
				return objectSchema({{"on", on}, {"frequency", range(low, 20000.0)},
					{"slope", {{"type", "integer"}, {"enum", {6, 12, 24, 36, 48}}}}});
			};
			Json band = objectSchema(
				{{"band", {{"type", "integer"}, {"minimum", 1}, {"maximum", 4}}}, {"on", on},
					{"type", enumSchema({"bell", "lowShelf", "lowCut", "highShelf", "highCut"})},
					{"frequency", range(20.0, 20000.0)}, {"gain", range(-24.0, 24.0)}, {"q", range(0.1, 12.0)}},
				{"band"});
			Json surround = Json::object();
			for (const processors::ParameterInfo& info : stripParameters())
				if (isSurroundPan(info.id))
				{
					const SurroundField* field = findSurroundField(info.id);
					if (field != nullptr)
						surround[field->key] = field->flag ? on : range(info.minimum, info.maximum);
				}
			Json strip = {{"gate",
							  {{"on", on}, {"threshold", range(-80.0, 0.0)}, {"range", range(-80.0, 0.0)},
								  {"attack", range(0.01, 100.0)}, {"release", range(1.0, 4000.0)}}},
				{"compressor",
					{{"on", on}, {"threshold", range(-60.0, 0.0)}, {"ratio", range(1.0, 20.0)},
						{"attack", range(0.1, 100.0)}, {"release", range(10.0, 2000.0)}, {"makeup", range(0.0, 24.0)}}},
				{"limiter", {{"on", on}, {"threshold", range(-30.0, 0.0)}, {"release", range(1.0, 1000.0)}}}};
			for (const StripField& field : g_stripFields)
				if (const processors::ParameterInfo* info = findStripParameter(field.id))
				{
					Json& schema = strip[field.module][field.key];
					if (field.choices.front() != nullptr)
						schema = enumSchema({field.choices.begin(),
							field.choices.begin() + static_cast<std::ptrdiff_t>(choiceCount(field))});
					else
						schema = info->stepped ? on : range(info->minimum, info->maximum);
				}
			for (Json& module : strip)
				module = objectSchema(std::move(module));
			Json order = arraySchema(enumSchema({g_stripPlaces.begin(), g_stripPlaces.end()}));
			order["minItems"] = order["maxItems"] = g_stripPlaces.size();
			strip["order"] = std::move(order);
			strip["preInserts"] = on;
			Json zones = arraySchema(enumSchema({"front", "rear", "left", "right"}));
			zones["minItems"] = 1;
			surround["objectZones"] = std::move(zones);
			surround["speakerSnap"] = on;
			surround["objectSize"] = range(0.0, 100.0);
			return {objectSchema(
						{{"gain", range(-24.0, 24.0)}, {"phase", on}, {"lowCut", cut(20.0)}, {"highCut", cut(50.0)}}),
				objectSchema({{"bypass", on}, {"bands", arraySchema(std::move(band))}}), objectSchema(std::move(strip)),
				objectSchema(std::move(surround))};
		}

		// An object schema that also allows null.
		Json nullable(Json schema)
		{
			schema["type"] = {"object", "null"};
			return schema;
		}

		// Lookups and checks. They throw CommandError, which fails the command with the message.

		std::string idText(ObjectId id)
		{
			return std::to_string(id);
		}

		std::string directRoutingRepeatText(ObjectId channel, const DirectRoutingRepeat& repeat)
		{
			return "direct routing slot " + std::to_string(repeat.slot) + " of channel " + idText(channel) +
				" would use destination " + idText(repeat.destination) + ", which slot " +
				std::to_string(repeat.first) + " already uses";
		}

		template <typename Map> auto& find(Map& objects, ObjectId id, const char* what)
		{
			const auto found = objects.find(id);
			if (found == objects.end())
				throw CommandError(std::string("no ") + what + " " + idText(id));
			return found->second;
		}

		Bus& findBus(Project& project, ObjectId id)
		{
			const auto found = std::find_if(
				project.busses.begin(), project.busses.end(), [id](const Bus& bus) { return bus.id == id; });
			if (found == project.busses.end())
				throw CommandError("no bus " + idText(id));
			return *found;
		}

		const Bus* busOrNull(const Project& project, ObjectId id)
		{
			const auto found = std::find_if(
				project.busses.begin(), project.busses.end(), [id](const Bus& bus) { return bus.id == id; });
			return found == project.busses.end() ? nullptr : &*found;
		}

		void require(bool condition, const std::string& message)
		{
			if (!condition)
				throw CommandError(message);
		}

		void requireRange(int64_t value, int64_t min, int64_t max, const std::string& name)
		{
			require(
				value >= min && value <= max, name + " must be " + std::to_string(min) + " to " + std::to_string(max));
		}

		// The format a command gives by name, or by its number of channels (see defaultFormat); both must agree.
		ChannelFormat channelFormat(const Json& parameters, ChannelFormat fallback)
		{
			std::optional<ChannelFormat> format;
			if (parameters.contains("format"))
			{
				const std::string name = parameters.at("format").get<std::string>();
				format = formatFromName(name);
				require(format.has_value() && *format != ChannelFormat::None, "unknown format " + name);
			}
			if (parameters.contains("channels"))
			{
				const int channels = parameters.at("channels").get<int>();
				requireRange(channels, 1, g_maxFormatChannels, "channels");
				if (!format)
					return defaultFormat(channels);
				require(channelCount(*format) == channels,
					std::string("format ") + formatName(*format) + " doesn't have " + std::to_string(channels) +
						" channels");
			}
			return format.value_or(fallback);
		}

		std::string color(const Json& parameters, const std::string& fallback)
		{
			if (!parameters.contains("color") || parameters.at("color").is_null())
				return parameters.contains("color") ? std::string() : fallback;
			const std::string value = parameters.at("color").get<std::string>();
			require(isColor(value), "color must be #rrggbb");
			return value;
		}

		// The tracks a track sits among: the top level or the folder's children.
		std::vector<ObjectId>& siblings(Project& project, ObjectId parent)
		{
			return parent == 0 ? project.tracks : project.trackById.at(parent).children;
		}

		ObjectId folderParent(Project& project, const Json& parameters)
		{
			const auto parent = parameters.value("parent", ObjectId{0});
			if (parent != 0)
				require(find(project.trackById, parent, "track").type == TrackType::Folder,
					"parent " + idText(parent) + " is not a folder track");
			return parent;
		}

		size_t insertIndex(const Json& parameters, const std::vector<ObjectId>& siblings)
		{
			const auto index = parameters.value("index", static_cast<int64_t>(siblings.size()));
			requireRange(index, 0, static_cast<int64_t>(siblings.size()), "index");
			return static_cast<size_t>(index);
		}

		// The track and every track inside it.
		std::vector<ObjectId> subtree(const Project& project, ObjectId id)
		{
			std::vector<ObjectId> ids{id};
			for (size_t i = 0; i < ids.size(); ++i)
				for (const ObjectId child : project.trackById.at(ids[i]).children)
					ids.push_back(child);
			return ids;
		}

		// Whether routing a channel to output would lead back to it, through outputs or sends.
		bool loops(const Project& project, ObjectId channel, ObjectId output)
		{
			return routingLoops(project, channel, output);
		}

		// Where the audio of the tracks in a folder goes unless routed elsewhere (reference manual p. 222): the group
		// channel of the nearest folder around them that has one, else the main mix.
		ObjectId folderOutput(const Project& project, ObjectId parent)
		{
			for (; parent != 0; parent = project.trackById.at(parent).parent)
				if (const ObjectId channel = project.trackById.at(parent).channel; channel != 0)
					return channel;
			return mainMix(project);
		}

		// The folder output of the track and every track inside it that has an audio channel.
		std::map<ObjectId, ObjectId> folderOutputs(const Project& project, ObjectId root)
		{
			std::map<ObjectId, ObjectId> outputs;
			for (const ObjectId id : subtree(project, root))
			{
				const Track& track = project.trackById.at(id);
				if (track.channel != 0 && track.type != TrackType::Midi)
					outputs[id] = folderOutput(project, track.parent);
			}
			return outputs;
		}

		// After tracks moved or a group channel went on or off: routes the channels of the tracks whose folder
		// output changed from before to the new one, unless that would make a loop. Only channels that still follow
		// the folder, i.e. play through the old folder output, move: one routed elsewhere by hand or disconnected
		// keeps its routing.
		void reroute(Project& project, const std::map<ObjectId, ObjectId>& before, CommandContext& context)
		{
			for (const auto& [id, output] : before)
			{
				const Track& track = project.trackById.at(id);
				const ObjectId now = folderOutput(project, track.parent);
				if (track.channel == 0 || now == output || loops(project, track.channel, now))
					continue;
				Channel& channel = project.channels.at(track.channel);
				if (channel.output != output)
					continue;
				channel.output = now;
				context.emit("channel.changed", {{"channel", toJson(channel)}});
			}
		}

		// The color the tracks in a folder take: with the user setting editing.applyFolderColor the folder's own
		// (p. 221), else none (empty).
		std::string folderColor(const Project& project, ObjectId folder, CommandContext& context)
		{
			if (folder == 0 ||
				!context.call("settings.get", {{"key", "editing.applyFolderColor"}}).at("value").get<bool>())
				return {};
			return project.trackById.at(folder).color;
		}

		// The color editing.autoTrackColor gives a track added at index among the siblings in parent (reference
		// manual p. 1621): none (default), the color of the track above it (previous), the color after that one in
		// the project's color set (previousPlusOne), the color last given to events or parts (lastApplied), or a
		// random color of the set (random).
		std::string autoTrackColor(const Project& project, ObjectId parent, size_t index, CommandContext& context)
		{
			const std::string mode =
				context.call("settings.get", {{"key", "editing.autoTrackColor"}}).at("value").get<std::string>();
			const std::vector<ProjectColor>& colors = project.colors;
			if (mode == "lastApplied")
				return project.lastAppliedColor;
			if (mode == "random")
			{
				// Each engine adds tracks on its own command thread.
				thread_local std::mt19937 random{std::random_device{}()};
				return colors[std::uniform_int_distribution<size_t>(0, colors.size() - 1)(random)].color;
			}
			if (mode != "previous" && mode != "previousPlusOne")
				return {};
			// The track above: the one before it among its siblings, or the last track inside that one if it is a
			// folder, or else the folder it is in.
			const std::vector<ObjectId>& list = parent == 0 ? project.tracks : project.trackById.at(parent).children;
			ObjectId above = parent;
			if (index > 0)
			{
				above = list[index - 1];
				while (!project.trackById.at(above).children.empty())
					above = project.trackById.at(above).children.back();
			}
			std::string previous = above == 0 ? std::string() : project.trackById.at(above).color;
			if (mode == "previous")
				return previous;
			const auto found = std::find_if(colors.begin(), colors.end(),
				[&previous](const ProjectColor& color) { return color.color == previous; });
			return found == colors.end() || found + 1 == colors.end() ? colors.front().color : (found + 1)->color;
		}

		// Gives a folder color to the tracks inside root, and to root itself with paintRoot.
		void paint(Project& project, ObjectId root, const std::string& color, bool paintRoot, CommandContext& context)
		{
			if (color.empty())
				return;
			for (const ObjectId id : subtree(project, root))
			{
				Track& track = project.trackById.at(id);
				if ((id == root && !paintRoot) || track.color == color)
					continue;
				track.color = color;
				context.emit("track.changed", {{"track", toJson(track)}});
			}
		}

		// Moves a track, with what it contains, to index among the tracks of the folder parent (0: the top level),
		// counted without it. Its audio and that of the tracks inside it follow the folders' group channels.
		void moveInto(Project& project, ObjectId id, ObjectId parent, int64_t index, CommandContext& context)
		{
			Track& track = find(project.trackById, id, "track");
			require(track.type != TrackType::Marker || parent == 0, "marker tracks can't be inside a folder");
			require(track.type != TrackType::Tempo || parent == 0, "the tempo track can't be inside a folder");
			require(track.type != TrackType::Signature || parent == 0, "the signature track can't be inside a folder");
			require(track.type != TrackType::Arranger || parent == 0, "the arranger track can't be inside a folder");
			require(track.type != TrackType::Transpose || parent == 0, "the transpose track can't be inside a folder");
			require(track.type != TrackType::Chord || parent == 0, "the chord track can't be inside a folder");
			const std::vector<ObjectId> moved = subtree(project, id);
			require(std::find(moved.begin(), moved.end(), parent) == moved.end(),
				"can't move a folder into itself or a folder inside it");
			const std::map<ObjectId, ObjectId> outputs = folderOutputs(project, id);

			std::vector<ObjectId>& from = siblings(project, track.parent);
			from.erase(std::find(from.begin(), from.end(), id));
			std::vector<ObjectId>& to = siblings(project, parent);
			requireRange(index, 0, static_cast<int64_t>(to.size()), "index");
			to.insert(to.begin() + index, id);
			const bool changed = track.parent != parent;
			track.parent = parent;
			context.emit("track.moved", {{"track", id}, {"parent", parent}, {"index", index}});
			reroute(project, outputs, context);
			if (changed)
				paint(project, id, folderColor(project, parent, context), true, context);
		}

		// The side-chain input (#74) of a send or direct route that a command's item changes, going to destination
		// after it: the item's, a plugin's first one for a new destination without it, or the one it has now. The names
		// are those of the item's fields.
		uint32_t routeSideChainInput(const Project& project, ObjectId destination, uint32_t now, const Json& item,
			const char* destinationName = "destination", const char* inputName = "sideChainInput")
		{
			if (!item.contains(inputName))
				return item.contains(destinationName) ? 0 : now;
			const auto input = item.at(inputName).get<int64_t>();
			constexpr int64_t strip = g_stripSideChainInput;
			constexpr int64_t stripEnd = strip + static_cast<int64_t>(g_stripSideChains.size());
			require((input >= 0 && input < static_cast<int64_t>(g_maxSideChainInputs)) ||
					(input >= strip && input < stripEnd),
				std::string(inputName) + " must be from 0 to " + std::to_string(g_maxSideChainInputs - 1) +
					", or from " + std::to_string(strip) + " to " + std::to_string(stripEnd - 1) +
					" for a channel strip's");
			require(input < strip || isSideChainDestination(project, destination, static_cast<uint32_t>(input)),
				"only a route to a channel with audio has a " + std::string(inputName) + " of its strip");
			require(input == 0 || isSideChainDestination(project, destination, static_cast<uint32_t>(input)),
				"only a route to a plugin's side-chain input has a " + std::string(inputName));
			// A route into an audio channel's strip can't become one to the channel itself. A new destination is the
			// caller's to check.
			require(item.contains(destinationName) || destination == 0 || input == now ||
					isOutputDestination(project, destination, static_cast<uint32_t>(input)),
				"destination " + idText(destination) + " takes no route with " + std::string(inputName) + " " +
					std::to_string(input));
			return static_cast<uint32_t>(input);
		}

		// The same for a channel's output, by channel.set's output and outputSideChainInput.
		void setOutputSideChainInput(const Project& project, Channel& channel, const Json& parameters)
		{
			uint32_t& input = channel.directRouting.sideChainInputs[0];
			input = routeSideChainInput(project, channel.output, input, parameters, "output", "outputSideChainInput");
			require(
				input == 0 || channel.format != ChannelFormat::None, "a MIDI channel plays into no side-chain input");
		}

		// sideChainInput: the output's, which says whether it goes into the strip of a channel that takes no audio
		// otherwise.
		void checkOutput(const Project& project, const Channel& channel, ObjectId output,
			const Channel* changed = nullptr, uint32_t sideChainInput = 0)
		{
			if (output == 0)
				return;
			if (project.trackById.at(channel.track).type == TrackType::Midi)
			{
				const auto target = project.channels.find(output);
				require(target != project.channels.end() && target->second.instrumentOutput.channel == 0 &&
						hostsInstrument(project.trackById.at(target->second.track).type),
					"a MIDI channel's output must be an instrument channel");
				return;
			}
			if (const Bus* bus = busOrNull(project, output))
			{
				require(bus->direction == BusDirection::Output, "bus " + idText(output) + " is an input bus");
			}
			else
			{
				require(isRouteDestination(project, output, sideChainInput),
					"output must be an output bus, a group or an effect channel, or a plugin's side-chain input");
			}
			require(!routingLoops(project, channel.id, output, changed),
				"routing channel " + idText(channel.id) + " to " + idText(output) + " would make a loop");
		}

		// Time.

		// A position or length in a time base, at most the longest project's end so that sums can't overflow (#1906).
		int64_t withinLongest(const Project& project, time::TimeBase base, int64_t value, const std::string& name)
		{
			const int64_t longest = longestPosition(project, base);
			require(value <= longest, name + " must be at most " + std::to_string(longest) + ", the longest project");
			return value;
		}

		time::Position position(const Project& project, const Track& track, const Json& value, const std::string& name)
		{
			const int64_t position = value.get<int64_t>();
			require(position >= 0, name + " must not be negative");
			return {track.timeBase, withinLongest(project, track.timeBase, position, name)};
		}

		// A MIDI part's end, in the time base of its position.
		time::Position partEnd(const MidiPart& part)
		{
			return {part.position.base, part.position.value + part.length};
		}

		int64_t rescale(int64_t value, double factor)
		{
			if (value == 0)
				return 0; // even when a tiny source rate makes the factor infinite
			const auto limit = static_cast<double>(time::g_maxPosition);
			return std::llround(std::clamp(static_cast<double>(value) * factor, -limit, limit));
		}

		// Only ruler tracks have a time format and a time offset.
		void requireRuler(TrackType type, const Json& parameters)
		{
			const bool ruler = type == TrackType::Ruler;
			require(ruler || !parameters.contains("timeFormat"), "only ruler tracks have a time format");
			require(ruler || (!parameters.contains("timeOffset") && !parameters.contains("timeOffsetOn")),
				"only ruler tracks have a time offset");
		}

		// A ruler track's timeOffset (in its time base, or "cursor": the project cursor's position) and timeOffsetOn.
		void setTimeOffset(const Project& project, Track& track, const Json& parameters, CommandContext& context)
		{
			if (const auto offset = parameters.find("timeOffset"); offset != parameters.end())
			{
				if (offset->is_string())
				{
					require(offset->get<std::string>() == "cursor", "timeOffset must be a position or \"cursor\"");
					const auto cursor = context.call("transport.get").at("position").get<time::Samples>();
					track.timeOffset = track.timeBase == time::TimeBase::Linear
						? cursor
						: project.tempo.toTicks(cursor, project.sampleRate);
				}
				else
				{
					const auto value = offset->get<int64_t>();
					require(value >= 0, "timeOffset must not be negative");
					track.timeOffset = value;
				}
			}
			track.timeOffsetOn = parameters.value("timeOffsetOn", track.timeOffsetOn);
		}
	}

	std::string newTrackColor(const Project& project, ObjectId parent, size_t index, CommandContext& context)
	{
		const std::string inherited = folderColor(project, parent, context);
		return inherited.empty() ? autoTrackColor(project, parent, index, context) : inherited;
	}

	void rebaseTrack(Project& project, Track& track, time::TimeBase base, CommandContext& context)
	{
		// The inactive versions' events and parts are in the track's time base too, and change without an event, since
		// nothing shows them.
		forEveryEventAndPart(
			project,
			[&](AudioEvent& event, bool plays)
			{
				if (event.track != track.id)
					return;
				event.position = time::rebase(event.position, base, project.tempo, project.sampleRate);
				// The Reset of the Slice Rules puts the event back there, also after a save and a load (#1672).
				if (event.sliceOrigin)
					event.sliceOrigin->timing.position =
						time::rebase(event.sliceOrigin->timing.position, base, project.tempo, project.sampleRate);
				if (plays)
					context.emit("audioEvent.changed", {{"event", toJson(event)}});
			},
			[&](AudioPart& part, bool plays)
			{
				if (part.track != track.id)
					return;
				const time::Position end = time::rebase(
					{part.position.base, part.position.value + part.length}, base, project.tempo, project.sampleRate);
				part.position = time::rebase(part.position, base, project.tempo, project.sampleRate);
				part.length = end.value - part.position.value;
				if (plays)
					context.emit("audioPart.changed", {{"part", toJson(part)}});
			},
			[&](MidiPart& part, bool plays)
			{
				if (part.track != track.id)
					return;
				const time::Position end = time::rebase(partEnd(part), base, project.tempo, project.sampleRate);
				part.position = time::rebase(part.position, base, project.tempo, project.sampleRate);
				part.length = end.value - part.position.value;
				if (plays)
					context.emit("midiPart.changed", {{"part", toJson(part)}});
			});
		for (auto& [id, marker] : project.markers)
			if (marker.track == track.id)
			{
				marker.position = time::rebase(marker.position, base, project.tempo, project.sampleRate);
				marker.end = time::rebase(marker.end, base, project.tempo, project.sampleRate);
				keepMinimumLength(project, marker); // rounding may have left it shorter than a sample
				context.emit("marker.changed", {{"marker", toJson(marker)}});
			}
		if (track.type == TrackType::Arranger && !project.arranger.events.empty())
		{
			for (ArrangerEvent& event : project.arranger.events)
			{
				event.position = time::rebase(event.position, base, project.tempo, project.sampleRate);
				event.end = time::rebase(event.end, base, project.tempo, project.sampleRate);
				keepMinimumLength(project, event);
			}
			context.emit("arranger.changed", arrangerJson(project));
		}
		if (track.type == TrackType::Transpose && !project.transpose.events.empty())
		{
			for (TransposeEvent& event : project.transpose.events)
				event.position = time::rebase(event.position, base, project.tempo, project.sampleRate);
			context.emit("transpose.changed", transposeJson(project));
		}
		if (track.type == TrackType::Video)
		{
			for (auto& [id, event] : project.videoEvents)
				if (event.track == track.id)
				{
					event.position = time::rebase(event.position, base, project.tempo, project.sampleRate);
					event.end = time::rebase(event.end, base, project.tempo, project.sampleRate);
					keepMinimumLength(project, event); // rounding may have left it shorter than a sample
					context.emit("videoEvent.changed", {{"event", toJson(event)}});
				}
		}
		if (track.type == TrackType::Chord)
		{
			for (std::vector<ChordEvent>* events : {&project.chords.events, &project.chords.scales})
				for (ChordEvent& event : *events)
					event.position = time::rebase(event.position, base, project.tempo, project.sampleRate);
			context.emit("chord.changed", chordJson(project));
		}
		for (auto& [id, lane] : project.automation)
			if (lane.track == track.id && (!lane.points.empty() || !lane.trim.empty()))
			{
				for (auto* points : {&lane.points, &lane.trim}) // and the trim curve kept apart (#122)
					for (auto& [pointId, point] : *points)
						point.position = time::rebase(point.position, base, project.tempo, project.sampleRate);
				context.emit("automationLane.changed", {{"lane", toJson(lane)}});
			}
		syncStashedSharedParts(track);
		track.timeOffset =
			time::rebase({track.timeBase, track.timeOffset}, base, project.tempo, project.sampleRate).value;
		track.timeBase = base;
	}

	void changeSampleRate(Project& project, double sampleRate, CommandContext* context)
	{
		const double factor = sampleRate / project.sampleRate;
		const auto rescalePosition = [factor](time::Position& position)
		{
			if (position.base == time::TimeBase::Linear)
				position.value = rescale(position.value, factor);
		};
		// Only linear positions are in samples; the inactive versions' events and parts change without an event, since
		// nothing shows them. An audio event's offset and length stay: they are frames of its file.
		forEveryEventAndPart(
			project,
			[&](AudioEvent& event, bool plays)
			{
				// Where it was before quantizing and before slicing too, which resetting puts it back to (#2957).
				if (event.quantizeOrigin)
				{
					rescalePosition(event.quantizeOrigin->original.position);
					rescalePosition(event.quantizeOrigin->quantized.position);
				}
				if (event.sliceOrigin)
					rescalePosition(event.sliceOrigin->timing.position);
				if (event.position.base != time::TimeBase::Linear)
					return;
				rescalePosition(event.position);
				if (context != nullptr && plays)
					context->emit("audioEvent.changed", {{"event", toJson(event)}});
			},
			[&](AudioPart& part, bool plays)
			{
				if (part.position.base != time::TimeBase::Linear)
					return;
				part.position.value = rescale(part.position.value, factor);
				part.length = rescale(part.length, factor);
				if (context != nullptr && plays)
					context->emit("audioPart.changed", {{"part", toJson(part)}});
			},
			[&](MidiPart& part, bool plays)
			{
				if (part.position.base != time::TimeBase::Linear)
					return;
				part.position.value = rescale(part.position.value, factor);
				part.length = rescale(part.length, factor);
				if (context != nullptr && plays)
					context->emit("midiPart.changed", {{"part", toJson(part)}});
			});
		for (auto& [id, lane] : project.automation)
		{
			bool changed = false;
			for (auto* points : {&lane.points, &lane.trim}) // and the trim curve kept apart (#122)
				for (auto& [pointId, point] : *points)
					if (point.position.base == time::TimeBase::Linear)
					{
						point.position.value = rescale(point.position.value, factor);
						changed = true;
					}
			if (context != nullptr && changed)
				context->emit("automationLane.changed", {{"lane", toJson(lane)}});
		}
		for (auto& [id, track] : project.trackById)
		{
			syncStashedSharedParts(track);
			if (track.type == TrackType::Ruler && track.timeBase == time::TimeBase::Linear)
			{
				track.timeOffset = rescale(track.timeOffset, factor);
				if (context != nullptr)
					context->emit("track.changed", {{"track", toJson(track)}});
			}
		}
		project.sampleRate = sampleRate;
		// At a lower rate, a short cycle marker may become shorter than a sample, in either time base.
		for (auto& [id, marker] : project.markers)
		{
			const bool linear = marker.position.base == time::TimeBase::Linear;
			if (linear)
			{
				marker.position.value = rescale(marker.position.value, factor);
				marker.end.value = rescale(marker.end.value, factor);
				if (marker.type == MarkerType::Cycle)
					marker.position.value = std::min(marker.position.value, time::g_maxPosition - 1);
			}
			if ((keepMinimumLength(project, marker) || linear) && context != nullptr)
				context->emit("marker.changed", {{"marker", toJson(marker)}});
		}
		bool arranged = false;
		for (ArrangerEvent& event : project.arranger.events)
		{
			if (event.position.base == time::TimeBase::Linear)
			{
				event.position.value = rescale(event.position.value, factor);
				event.end.value = rescale(event.end.value, factor);
				event.position.value = std::min(event.position.value, time::g_maxPosition - 1);
				arranged = true;
			}
			arranged = keepMinimumLength(project, event) || arranged;
		}
		if (context != nullptr && arranged)
			context->emit("arranger.changed", arrangerJson(project));
		for (auto& [id, event] : project.videoEvents)
		{
			const bool linear = event.position.base == time::TimeBase::Linear;
			if (linear)
			{
				event.position.value = rescale(event.position.value, factor);
				event.end.value = rescale(event.end.value, factor);
			}
			if ((keepMinimumLength(project, event) || linear) && context != nullptr)
				context->emit("videoEvent.changed", {{"event", toJson(event)}});
		}
		bool transposed = false;
		for (TransposeEvent& event : project.transpose.events)
			if (event.position.base == time::TimeBase::Linear)
			{
				event.position.value = rescale(event.position.value, factor);
				transposed = true;
			}
		if (context != nullptr && transposed)
			context->emit("transpose.changed", transposeJson(project));
		bool chorded = false;
		for (std::vector<ChordEvent>* events : {&project.chords.events, &project.chords.scales})
			for (ChordEvent& event : *events)
				if (event.position.base == time::TimeBase::Linear)
				{
					event.position.value = rescale(event.position.value, factor);
					chorded = true;
				}
		if (context != nullptr && chorded)
			context->emit("chord.changed", chordJson(project));
	}

	namespace
	{
		int64_t countTracks(const Project& project, TrackType type)
		{
			return std::count_if(project.trackById.begin(), project.trackById.end(),
				[type](const auto& entry) { return entry.second.type == type; });
		}

		// The first marker track is called "Markers", the next ones "Marker 01", "Marker 02" and so on.
		std::string defaultTrackName(const Project& project, TrackType type)
		{
			const auto count = countTracks(project, type);
			if (type == TrackType::Marker && count == 0)
				return "Markers";
			if (type == TrackType::Tempo)
				return "Tempo";
			if (type == TrackType::Signature)
				return "Signature";
			if (type == TrackType::Arranger)
				return "Arranger";
			if (type == TrackType::Transpose)
				return "Transpose";
			if (type == TrackType::Chord)
				return "Chord";
			const std::string number = std::to_string(type == TrackType::Marker ? count : count + 1);
			return trackTypeEntry(type).defaultName + std::string(number.size() < 2 ? " 0" : " ") + number;
		}

		void activateMarkerTrack(Project& project, ObjectId track, CommandContext& context)
		{
			if (project.activeMarkerTrack == track)
				return;
			project.activeMarkerTrack = track;
			context.emit("marker.trackActivated", {{"track", track}});
		}

		void announceFinalMarkerTrack(const Project& project, ObjectId before, CommandContext& context)
		{
			context.discardEvents("marker.trackActivated");
			if (project.activeMarkerTrack != before)
				context.emit("marker.trackActivated", {{"track", project.activeMarkerTrack}});
		}

		// Automation.

		// The target of a lane for a plugin in one of a track's or a bus's slots.
		AutomationTarget pluginAutomationTarget(const Project& project, const char* ownerKind, ObjectId owner,
			const std::vector<ObjectId>& slots, const Json& json)
		{
			for (const auto& [key, value] : json.items())
				require(key == "type" || key == "slot" || key == "parameter",
					std::string("target.") + key + " doesn't belong to a plugin target");
			require(json.contains("slot") && json.at("slot").is_number_unsigned(),
				"target.slot must be a slot id (see plugin.list)");
			AutomationTarget target;
			target.type = AutomationTargetType::Plugin;
			target.slot = json.at("slot").get<ObjectId>();
			require(std::find(slots.begin(), slots.end(), target.slot) != slots.end(),
				std::string(ownerKind) + " " + idText(owner) + " has no plugin slot " + idText(target.slot));
			const Slot& slot = project.slots.at(target.slot);
			require(json.contains("parameter"), "target.parameter is required");
			const auto parameter = json.at("parameter").get<int64_t>();
			require(isParameterId(json.at("parameter")), "target.parameter must be a parameter id");
			const processors::BuiltinInfo* builtin = processors::findBuiltinPlugin(slot.plugin);
			bool known =
				builtin != nullptr && processors::findParameter(*builtin, static_cast<uint32_t>(parameter)) != nullptr;
			if (!known)
			{
				// A plugin that isn't built in reported its parameters when the engine made it (#70).
				const auto reported = project.pluginParameters.find(slot.id);
				known = reported != project.pluginParameters.end() &&
					std::any_of(reported->second.begin(), reported->second.end(),
						[&parameter](const PluginParameter& each)
						{
							return each.id == static_cast<uint32_t>(parameter) && each.automatable && !each.hidden &&
								!each.readOnly;
						});
			}
			require(known,
				slot.plugin + " has no parameter " + json.at("parameter").dump() +
					" to automate (a plugin reports its parameters once it runs)");
			target.parameter = static_cast<uint32_t>(parameter);
			return target;
		}

		// A lane's target from a command, checked against the track it automates.
		AutomationTarget automationTarget(const Project& project, const Track& track, const Json& json)
		{
			const std::optional<AutomationTargetType> parsed =
				automationTargetTypeFromName(json.at("type").get<std::string>());
			if (!parsed.has_value())
				throw CommandError(
					"target.type must be volume, pan, panLeft, panRight, mute, instrument, plugin, strip, midiEffect, "
					"controller, pitchBend, channelPressure, polyPressure, sendLevel, sendOn, sendPreFader or "
					"directRoute");
			const AutomationTargetType type = *parsed;
			AutomationTarget target;
			target.type = type;
			require(track.channel != 0, "track " + idText(track.id) + " has no channel to automate");
			const Channel& channel = project.channels.at(track.channel);
			const bool midi = track.type == TrackType::Midi || track.type == TrackType::Instrument;
			const auto only = [&json, type](std::initializer_list<const char*> keys)
			{
				for (const auto& [key, value] : json.items())
					require(key == "type" ||
							std::any_of(keys.begin(), keys.end(), [&key = key](const char* k) { return key == k; }),
						std::string("target.") + key + " doesn't belong to a " + automationTargetTypeName(type) +
							" target");
			};
			const auto midiChannel = [&json]()
			{
				const auto value = json.value("channel", int64_t{0});
				requireRange(value, 0, 15, "target.channel");
				return static_cast<uint8_t>(value);
			};
			switch (target.type)
			{
			case AutomationTargetType::SendOn:
			case AutomationTargetType::SendPreFader:
			case AutomationTargetType::SendLevel:
				only({"number"});
				require(channel.format != ChannelFormat::None, "only audio channels have audio sends");
				require(json.contains("number"), "target.number is required");
				requireRange(json.at("number").get<int64_t>(), 1, g_maxSends, "target.number");
				target.number = json.at("number").get<uint8_t>();
				break;
			case AutomationTargetType::DirectRoute:
				only({"number"});
				require(channel.format != ChannelFormat::None, "only audio channels have direct routing");
				require(json.contains("number"), "target.number is required");
				requireRange(json.at("number").get<int64_t>(), 1, g_maxDirectRoutes, "target.number");
				target.number = json.at("number").get<uint8_t>();
				break;
			case AutomationTargetType::Volume:
			case AutomationTargetType::Pan:
			case AutomationTargetType::PanLeft:
			case AutomationTargetType::PanRight:
				only({});
				require(channel.format != ChannelFormat::None ||
						(track.type == TrackType::Vca && target.type == AutomationTargetType::Volume),
					track.type == TrackType::Vca ? "a VCA track has no pan" : "a MIDI track has no volume or pan");
				break;
			case AutomationTargetType::Mute:
				only({});
				require(channel.format != ChannelFormat::None || track.type == TrackType::Midi,
					"a VCA track's mute isn't automated");
				break;
			case AutomationTargetType::Instrument:
			{
				only({"parameter"});
				// A MIDI track's are those of the instrument it plays (#639).
				const Channel* played = instrumentChannelOf(project, track);
				require(played != nullptr,
					"only instrument tracks, rack returns and MIDI tracks routed to an instrument have an instrument");
				require(!played->instrument.empty(), "track " + idText(track.id) + " plays no instrument");
				require(json.contains("parameter"), "target.parameter is required");
				const auto parameter = json.at("parameter").get<int64_t>();
				require(isParameterId(json.at("parameter")), "target.parameter must be a parameter id");
				const processors::BuiltinInfo* info = processors::findBuiltin(played->instrument);
				bool known =
					info != nullptr && processors::findParameter(*info, static_cast<uint32_t>(parameter)) != nullptr;
				if (!known && isPluginId(played->instrument))
				{
					// A hosted plugin instrument reported its parameters when the engine made it (#73).
					const auto reported = project.pluginParameters.find(played->id);
					known = reported != project.pluginParameters.end() &&
						std::any_of(reported->second.begin(), reported->second.end(),
							[&parameter](const PluginParameter& each)
							{
								return each.id == static_cast<uint32_t>(parameter) && each.automatable &&
									!each.hidden && !each.readOnly;
							});
				}
				require(known, played->instrument + " has no parameter " + std::to_string(parameter));
				target.parameter = static_cast<uint32_t>(parameter);
				break;
			}
			case AutomationTargetType::Plugin:
				target = pluginAutomationTarget(project, "track", track.id, channel.slots, json);
				break;
			case AutomationTargetType::Strip:
				only({"parameter"});
				require(channel.format != ChannelFormat::None,
					track.type == TrackType::Vca ? "a VCA track has no channel strip sections"
												 : "a MIDI track has no channel strip sections");
				require(json.contains("parameter"), "target.parameter is required");
				require(isParameterId(json.at("parameter")) &&
						findStripParameter(json.at("parameter").get<uint32_t>()) != nullptr,
					"the channel strip has no parameter " + json.at("parameter").dump() + " (see parameter.list)");
				target.parameter = json.at("parameter").get<uint32_t>();
				break;
			case AutomationTargetType::Controller:
			case AutomationTargetType::PolyPressure: // number: the pitch
				only({"number", "channel"});
				require(midi, "MIDI controllers are automated on MIDI and instrument tracks");
				require(json.contains("number"), "target.number is required");
				requireRange(json.at("number").get<int64_t>(), 0, 127, "target.number");
				target.number = json.at("number").get<uint8_t>();
				target.channel = midiChannel();
				break;
			case AutomationTargetType::PitchBend:
			case AutomationTargetType::ChannelPressure:
				only({"channel"});
				require(midi, "MIDI controllers are automated on MIDI and instrument tracks");
				target.channel = midiChannel();
				break;
			case AutomationTargetType::MidiEffect:
			{
				only({"number", "parameter"});
				require(midi, "only MIDI and instrument tracks have MIDI inserts and sends");
				require(json.contains("number") && json.at("number").is_number_integer(),
					"target.number is required: the slot, 0 to 3 the MIDI inserts, 4 to 7 the MIDI sends");
				requireRange(json.at("number").get<int64_t>(), 0, 7, "target.number");
				target.number = json.at("number").get<uint8_t>();
				const midi::EffectSlot& slot = midiEffectSlot(channel, target.number);
				const processors::BuiltinInfo* info = processors::findMidiEffect(slot.effect);
				require(info != nullptr,
					"MIDI slot " + std::to_string(target.number) + " of track " + idText(track.id) +
						" holds no effect");
				require(json.contains("parameter"), "target.parameter is required");
				require(isParameterId(json.at("parameter")) &&
						processors::findParameter(*info, json.at("parameter").get<uint32_t>()) != nullptr,
					slot.effect + " has no parameter " + json.at("parameter").dump());
				target.parameter = json.at("parameter").get<uint32_t>();
				break;
			}
			}
			return target;
		}

		const Bus& busWithId(const Project& project, ObjectId id)
		{
			const Bus* bus = busOrNull(project, id);
			if (bus == nullptr)
				throw CommandError("no bus " + idText(id));
			return *bus;
		}

		// The target of a lane on a bus: a parameter of the strip's sections (#2339), a parameter of the plugins in its
		// slots or, on a top-level output bus, a direct routing switch (#108).
		AutomationTarget busAutomationTarget(const Project& project, const Bus& bus, const Json& json)
		{
			AutomationTarget target;
			if (json.at("type") == "volume")
			{
				for (const auto& [key, value] : json.items())
					require(key == "type", "target." + key + " doesn't apply to a bus's lane");
				target.type = AutomationTargetType::Volume;
				return target;
			}
			if (json.at("type") == "plugin")
			{
				const ConstInsertChain chain = insertChain(project, bus.id);
				require(static_cast<bool>(chain), "only a top-level bus has plugin slots");
				return pluginAutomationTarget(project, "bus", bus.id, *chain.slots, json);
			}
			if (json.at("type") == "directRoute")
			{
				require(hasHardwareRouting(bus), "only a top-level output bus has direct routing");
				for (const auto& [key, value] : json.items())
					require(
						key == "type" || key == "number", "target." + key + " doesn't belong to a directRoute target");
				require(json.contains("number"), "target.number is required");
				requireRange(json.at("number").get<int64_t>(), 1, g_maxDirectRoutes, "target.number");
				target.type = AutomationTargetType::DirectRoute;
				target.number = json.at("number").get<uint8_t>();
				return target;
			}
			require(json.at("type") == "strip",
				"a bus has lanes of volume, strip parameters, its plugins' parameters and direct routing switches "
				"only: target.type must be volume, strip, plugin or directRoute");
			for (const auto& [key, value] : json.items())
				require(key == "type" || key == "parameter", "target." + key + " doesn't apply to a bus's lane");
			require(json.contains("parameter") && isParameterId(json.at("parameter")) &&
					findStripParameter(json.at("parameter").get<uint32_t>()) != nullptr &&
					!isSurroundPan(json.at("parameter").get<uint32_t>()),
				"the bus's strip has no parameter " + json.value("parameter", Json()).dump() + " (see parameter.list)");
			target.type = AutomationTargetType::Strip;
			target.parameter = json.at("parameter").get<uint32_t>();
			return target;
		}

		// The direct routing slots, as bits, that channel.set's or bus.set's directRouting switches, and those of them
		// that it switches on.
		struct SwitchedRoutes
		{
			uint8_t named = 0;
			uint8_t on = 0;
		};

		SwitchedRoutes switchedRoutes(const Json& routing)
		{
			SwitchedRoutes switched;
			for (const Json& route : routing.value("routes", Json::array()))
				if (route.contains("active"))
				{
					const auto slot = static_cast<uint8_t>(1u << (route.at("slot").get<unsigned>() - 1));
					switched.named |= slot;
					if (route.at("active").get<bool>())
						switched.on |= slot;
				}
			return switched;
		}

		// The track whose time base a lane's points have; a bus has none, its lanes are musical (the default track).
		const Track& laneTrack(const Project& project, const AutomationLane& lane)
		{
			static const Track busTrack;
			const auto track = project.trackById.find(lane.track);
			return track != project.trackById.end() ? track->second : busTrack;
		}

		// Whether the bus has Write Automation on (#2339).
		bool busWrites(const Project& project, ObjectId bus)
		{
			return std::any_of(project.busses.begin(), project.busses.end(),
				[bus](const Bus& each) { return each.id == bus && each.writeAutomation; });
		}

		// Whether the track or the bus of a lane has Write Automation on: every parameter of it writes.
		bool writesEverything(const Project& project, const AutomationLane& lane)
		{
			return lane.bus != 0 ? busWrites(project, lane.bus) : project.trackById.at(lane.track).writeAutomation;
		}

		// The parameter of an instrument, a plugin or the channel strip that a lane automates, or none for the other
		// targets and for parameters that are gone.
		std::optional<processors::ParameterInfo> automatedParameter(const Project& project, const AutomationLane& lane)
		{
			if (lane.target.type == AutomationTargetType::Strip)
			{
				const processors::ParameterInfo* strip = findStripParameter(lane.target.parameter);
				if (strip == nullptr)
					return std::nullopt;
				return *strip;
			}
			if (lane.target.type == AutomationTargetType::Plugin)
			{
				const auto slot = project.slots.find(lane.target.slot);
				if (slot == project.slots.end())
					return std::nullopt;
				if (const processors::BuiltinInfo* info = processors::findBuiltinPlugin(slot->second.plugin))
					if (const processors::ParameterInfo* parameter =
							processors::findParameter(*info, lane.target.parameter))
						return *parameter;
				// A plugin that isn't built in reported its parameters when the engine made it (#70).
				if (const auto reported = project.pluginParameters.find(slot->first);
					reported != project.pluginParameters.end())
					for (const PluginParameter& each : reported->second)
						if (each.id == lane.target.parameter && each.automatable && !each.hidden && !each.readOnly)
							return processors::ParameterInfo{each.id, each.name, each.minimum, each.maximum,
								each.defaultValue, {}, each.stepped, each.stepCount, {}};
				return std::nullopt;
			}
			const processors::BuiltinInfo* info = nullptr;
			if (lane.target.type == AutomationTargetType::Instrument)
			{
				const Channel* played = instrumentChannelOf(project, project.trackById.at(lane.track));
				if (played == nullptr)
					return std::nullopt;
				info = processors::findBuiltin(played->instrument);
				if (info == nullptr)
				{
					// A hosted plugin instrument reported its parameters when the engine made it (#73).
					if (!isPluginId(played->instrument))
						return std::nullopt;
					const auto reported = project.pluginParameters.find(played->id);
					if (reported == project.pluginParameters.end())
						return std::nullopt;
					for (const PluginParameter& each : reported->second)
						if (each.id == lane.target.parameter && each.automatable && !each.hidden && !each.readOnly)
							return processors::ParameterInfo{each.id, each.name, each.minimum, each.maximum,
								each.defaultValue, {}, each.stepped, each.stepCount, {}};
					return std::nullopt;
				}
			}
			if (lane.target.type == AutomationTargetType::MidiEffect)
				info = processors::findMidiEffect(
					midiEffectSlot(project.channels.at(project.trackById.at(lane.track).channel), lane.target.number)
						.effect);
			if (info == nullptr)
				return std::nullopt;
			const processors::ParameterInfo* parameter = processors::findParameter(*info, lane.target.parameter);
			if (parameter == nullptr)
				return std::nullopt;
			return *parameter;
		}

		// Whether a lane has a step curve: mute and stepped parameters.
		bool stepCurve(const Project& project, const AutomationLane& lane)
		{
			const std::optional<processors::ParameterInfo> parameter = automatedParameter(project, lane);
			return isSwitchAutomation(lane.target.type) || (parameter.has_value() && parameter->stepped);
		}

		// The mode a lane's passes end by: on/off switches always latch, whatever the write mode (reference manual
		// pp. 493, 887).
		AutomationWriteMode writeModeOf(const Project& project, const AutomationLane& lane, AutomationWriteMode mode)
		{
			const std::optional<processors::ParameterInfo> parameter = automatedParameter(project, lane);
			const bool onOff = isSwitchAutomation(lane.target.type) ||
				(parameter && parameter->stepped && parameter->stepCount <= 1 &&
					parameter->maximum - parameter->minimum == 1.0);
			return onOff ? AutomationWriteMode::Latch : mode;
		}

		// Whether a track or a bus (owner) can have a lane for a target: what automationLane.add takes, so that a write
		// adds no lane that the project's loader leaves out (#2954).
		bool canAutomate(const Project& project, ObjectId owner, const AutomationTarget& target)
		{
			try
			{
				if (const auto track = project.trackById.find(owner); track != project.trackById.end())
					automationTarget(project, track->second, toJson(target));
				else
					busAutomationTarget(project, busWithId(project, owner), toJson(target));
				return true;
			}
			catch (const CommandError&)
			{
				return false;
			}
		}

		// The values a lane's points can have, in its target's unit.
		std::pair<double, double> automationRange(const Project& project, const AutomationLane& lane)
		{
			switch (lane.target.type)
			{
			case AutomationTargetType::Volume:
			case AutomationTargetType::SendLevel:
				return {g_minChannelVolume, project.maxVolume};
			case AutomationTargetType::Pan:
			case AutomationTargetType::PanLeft:
			case AutomationTargetType::PanRight:
				return {-1.0, 1.0};
			case AutomationTargetType::SendOn:
			case AutomationTargetType::SendPreFader:
			case AutomationTargetType::DirectRoute:
			case AutomationTargetType::Mute:
				return {0.0, 1.0};
			case AutomationTargetType::Instrument:
			case AutomationTargetType::Plugin:
			case AutomationTargetType::Strip:
			case AutomationTargetType::MidiEffect:
			{
				if (const std::optional<processors::ParameterInfo> parameter = automatedParameter(project, lane))
					return {parameter->minimum, parameter->maximum};
				if (lane.target.type == AutomationTargetType::Strip) // from a newer build's file
					throw CommandError("the channel strip has no parameter " + std::to_string(lane.target.parameter));
				std::string owner = "instrument";
				if (lane.target.type == AutomationTargetType::Plugin)
					owner = "plugin";
				else if (lane.target.type == AutomationTargetType::MidiEffect)
					owner = "MIDI effect";
				throw CommandError("the " + owner + " of automation lane " + idText(lane.id) + " has no parameter " +
					std::to_string(lane.target.parameter) + " any more");
			}
			case AutomationTargetType::Controller:
			case AutomationTargetType::PitchBend:
			case AutomationTargetType::ChannelPressure:
			case AutomationTargetType::PolyPressure:
				return {0.0, 1.0};
			}
			return {0.0, 1.0};
		}

		std::string numberText(double value)
		{
			std::ostringstream text;
			text << value;
			return text.str();
		}

		// Changes a point by what a command gives for it, checked. Positions are in the time base of the lane's track.
		// On a step curve, points are steps with whole values (reference manual p. 870: step curves for on/off
		// parameters, such as mute).
		void changePoint(const Project& project, AutomationPoint& point, const Json& item, const std::string& name,
			const Track& track, const std::pair<double, double>& range,
			const std::optional<processors::ParameterInfo>& parameter, bool stepped)
		{
			if (item.contains("position"))
				point.position = position(project, track, item.at("position"), name + ".position");
			if (item.contains("value"))
			{
				point.value = item.at("value").get<double>();
				require(point.value >= range.first && point.value <= range.second,
					name + ".value must be from " + numberText(range.first) + " to " + numberText(range.second));
			}
			if (item.contains("shape"))
			{
				const std::optional<AutomationShape> shape =
					automationShapeFromName(item.at("shape").get<std::string>());
				if (!shape.has_value())
					throw CommandError(name + ".shape must be step, linear or curve");
				point.shape = *shape;
			}
			if (item.contains("curve"))
			{
				point.curve = item.at("curve").get<double>();
				require(point.curve >= -1.0 && point.curve <= 1.0, name + ".curve must be from -1 to 1");
			}
			if (item.contains("terminator"))
				point.terminator = item.at("terminator").get<bool>();
			if (stepped)
			{
				point.shape = AutomationShape::Step;
				point.value = parameter && parameter->stepped
					? dsp::clampParameterStep(
						  point.value, range.first, range.second, parameter->stepCount, parameter->stepped)
					: std::round(point.value);
			}
			if (point.shape != AutomationShape::Curve)
				point.curve = 0.0;
		}

		Json pointsJson(const std::vector<AutomationPoint>& points)
		{
			Json list = Json::array();
			for (const AutomationPoint& point : points)
				list.push_back(toJson(point));
			return list;
		}

		// The lane of a track or bus (its owner) and target, or nullptr.
		AutomationLane* laneOf(Project& project, ObjectId owner, const AutomationTarget& target)
		{
			for (auto& [id, lane] : project.automation)
				if (automationOwner(lane) == owner && lane.target == target)
					return &lane;
			return nullptr;
		}

		// The value a lane's curve has at a position, from its points alone, as a write pass sees the curve it
		// writes over (reference manual pp. 870-871): steps hold their value, linear ramps and curves bend to the
		// next point, and points at one position have the last one's value from there on. Before the first point the
		// first one's value and after the last the last one's, unless the project uses virgin territory, where those
		// stretches are gaps, as is the stretch after a terminator point up to the next one. nullopt in a gap, and
		// for a lane without points, whose parameter the caller knows the static value of.
		std::optional<double> curveValueAt(
			const Project& project, const std::map<ObjectId, AutomationPoint>& points, int64_t at)
		{
			if (points.empty())
				return std::nullopt;
			std::vector<const AutomationPoint*> sorted;
			sorted.reserve(points.size());
			for (const auto& [id, point] : points)
				sorted.push_back(&point);
			std::stable_sort(sorted.begin(), sorted.end(), [](const AutomationPoint* a, const AutomationPoint* b)
				{ return a->position.value < b->position.value; });
			size_t next = 0;
			while (next < sorted.size() && sorted[next]->position.value <= at)
				++next;
			if (next == 0)
				return project.virginTerritory ? std::nullopt : std::optional<double>{sorted.front()->value};
			const AutomationPoint* last = sorted.back();
			if (next == sorted.size())
			{
				if (last->position.value == at)
					return last->value; // the gap a terminator or virgin territory makes starts after the point
				if (last->terminator || project.virginTerritory)
					return std::nullopt;
				return last->value;
			}
			const AutomationPoint* from = sorted[next - 1];
			if (from->position.value == at)
				return from->value;
			if (from->terminator)
				return std::nullopt;
			if (from->shape == AutomationShape::Step)
				return from->value;
			const AutomationPoint* to = sorted[next];
			const double x = static_cast<double>(at - from->position.value) /
				static_cast<double>(to->position.value - from->position.value);
			if (from->shape == AutomationShape::Curve)
			{
				const double k = 6.0 * from->curve;
				const double bent = k == 0.0 ? x : (1.0 - std::exp(-k * x)) / (1.0 - std::exp(-k));
				return from->value + ((to->value - from->value) * bent);
			}
			return from->value + ((to->value - from->value) * x);
		}

		// Freezes a lane's trim curve (reference manual p. 889): its points become the curve trimmed by it, before,
		// the curve a write pass in trim mode started with, and the lane keeps no trim curve apart any more.
		void freezeTrim(Project& project, AutomationLane& lane, const std::map<ObjectId, AutomationPoint>& before,
			const std::map<ObjectId, AutomationPoint>& trim)
		{
			lane.points = before;
			lane.trim = trim;
			freezeLaneTrim(project, lane);
		}

		// What a write pass in trim mode wrote, its trim curve over the curve it started with (before): kept apart
		// in the lane until it is frozen, or with Freeze Trim On Pass End frozen into the lane's points as it goes,
		// so that the curve is trimmed as the cursor passes over it (reference manual pp. 888-889, 894).
		void writeTrim(Project& project, AutomationLane& lane, const std::map<ObjectId, AutomationPoint>& before,
			const std::map<ObjectId, AutomationPoint>& trimCurve)
		{
			if (project.automationSettings.freezeTrim == "onPassEnd")
				freezeTrim(project, lane, before, trimCurve);
			else
				lane.trim = trimCurve;
		}

		// Where the project cursor is, in a track's time base.
		int64_t cursorInBase(const Project& project, const Track& track, const Json& transport)
		{
			return time::rebase({time::TimeBase::Linear, transport.at("position").get<int64_t>()}, track.timeBase,
				project.tempo, project.sampleRate)
				.value;
		}

		// Passes an automation lane's read/write state on to the channels linked to its track's channel, to their
		// lanes for the same target (p. 458).
		void passReadWriteOn(Project& project, const AutomationLane& lane, bool linked, CommandContext& context)
		{
			if (!linked)
				return;
			const auto track = project.trackById.find(lane.track);
			if (track == project.trackById.end() || track->second.channel == 0)
				return;
			for (const ObjectId other : linkedTo(project, track->second.channel, "automation", true))
			{
				const ObjectId otherTrack = project.channels.at(other).track;
				for (auto& [id, otherLane] : project.automation)
					if (otherLane.track == otherTrack && otherLane.target == lane.target && id != lane.id &&
						(otherLane.read != lane.read || otherLane.write != lane.write))
					{
						otherLane.read = lane.read;
						otherLane.write = lane.write;
						context.emit("automationLane.changed", {{"lane", toJson(otherLane)}});
					}
			}
		}

		Json addAutomationLane(Project& project, CommandContext& context)
		{
			const Json& parameters = context.parameters();
			AutomationLane lane;
			require(parameters.contains("track") != parameters.contains("bus"), "give either a track or a bus");
			if (parameters.contains("bus"))
			{
				lane.bus = parameters.at("bus").get<ObjectId>();
				lane.target = busAutomationTarget(project, busWithId(project, lane.bus), parameters.at("target"));
			}
			else
			{
				lane.track = parameters.at("track").get<ObjectId>();
				const Track& track = find(project.trackById, lane.track, "track");
				lane.target = automationTarget(project, track, parameters.at("target"));
			}
			lane.read = parameters.value("read", true);
			lane.write = parameters.value("write", false);
			lane.suspendRead = parameters.value("suspendRead", false);
			lane.suspendWrite = parameters.value("suspendWrite", false);
			for (const auto& [id, other] : project.automation)
				require(automationOwner(other) != automationOwner(lane) || !(other.target == lane.target),
					std::string(lane.bus != 0 ? "bus " : "track ") + idText(automationOwner(lane)) +
						" already has this automation lane: " + idText(id));
			lane.id = project.newId();
			Json result = {{"lane", toJson(lane)}};
			const ObjectId id = lane.id;
			project.automation[id] = std::move(lane);
			context.emit("automationLane.added", result);
			// The read/write states of linked channels' lanes go on with it (p. 458).
			if (parameters.contains("read") || parameters.contains("write"))
				passReadWriteOn(project, project.automation.at(id), parameters.value("linked", true), context);
			return result;
		}

		Json setAutomationLane(Project& project, CommandContext& context)
		{
			const Json& parameters = context.parameters();
			AutomationLane& lane = find(project.automation, parameters.at("lane").get<ObjectId>(), "automation lane");
			lane.read = parameters.value("read", lane.read);
			lane.write = parameters.value("write", lane.write);
			lane.suspendRead = parameters.value("suspendRead", lane.suspendRead);
			lane.suspendWrite = parameters.value("suspendWrite", lane.suspendWrite);
			if (parameters.contains("trim"))
			{
				// The trim curve, edited in stop mode (reference manual p. 888): changes of at most the whole range.
				require(lane.target.type == AutomationTargetType::Volume, "only volume lanes have a trim curve");
				require(lane.bus == 0, "only a track's lane has a trim curve");
				const std::pair<double, double> range = automationRange(project, lane);
				const double span = range.second - range.first;
				const Track& track = project.trackById.at(lane.track);
				const Json& items = parameters.at("trim");
				std::vector<AutomationPoint> points;
				for (size_t i = 0; i < items.size(); ++i)
				{
					AutomationPoint point;
					point.position.base = track.timeBase;
					changePoint(project, point, items[i], "trim[" + std::to_string(i) + "]", track, {-span, span},
						std::nullopt, false);
					points.push_back(point);
				}
				lane.trim.clear();
				for (AutomationPoint& point : points)
				{
					point.id = project.newId();
					lane.trim[point.id] = point;
				}
			}
			Json result = {{"lane", toJson(lane)}};
			if (parameters.contains("read") || parameters.contains("write"))
				passReadWriteOn(project, lane, parameters.value("linked", true), context);
			context.emit("automationLane.changed", result);
			return result;
		}

		Json removeAutomationLane(Project& project, CommandContext& context)
		{
			const ObjectId id = context.parameters().at("lane").get<ObjectId>();
			find(project.automation, id, "automation lane");
			project.automation.erase(id);
			context.emit("automationLane.removed", {{"lane", id}});
			return Json::object();
		}

		Json listAutomationLanes(const Project& project, CommandContext& context)
		{
			const auto track = context.parameters().value("track", ObjectId{0});
			if (const auto bus = context.parameters().value("bus", ObjectId{0}); bus != 0)
			{
				require(track == 0, "give a track or a bus, not both");
				require(busOrNull(project, bus) != nullptr, "no bus " + idText(bus));
				Json busLanes = Json::array();
				for (const auto& [laneId, lane] : project.automation)
					if (lane.bus == bus)
						busLanes.push_back(toJson(lane));
				return {{"lanes", std::move(busLanes)}};
			}
			if (track != 0)
				require(project.trackById.count(track) != 0, "no track " + idText(track));
			Json lanes = Json::array();
			for (const ObjectId id : project.trackOrder())
				if (track == 0 || id == track)
					for (const auto& [laneId, lane] : project.automation)
						if (lane.track == id)
							lanes.push_back(toJson(lane));
			return {{"lanes", std::move(lanes)}};
		}

		// The range of a trim curve's values: its changes, at most the whole range of the target either way.
		std::pair<double, double> trimRange(const Project& project, const AutomationLane& lane)
		{
			const std::pair<double, double> range = automationRange(project, lane);
			return {range.first - range.second, range.second - range.first};
		}

		// The points an automationPoint command edits: the lane's, or with trim its trim curve (#2485).
		std::map<ObjectId, AutomationPoint>& editedPoints(AutomationLane& lane, bool trim)
		{
			return trim ? lane.trim : lane.points;
		}

		void announcePoints(
			AutomationLane& lane, bool trim, const char* event, const Json& points, CommandContext& context)
		{
			if (trim) // the lane carries its trim curve
				context.emit("automationLane.changed", {{"lane", toJson(lane)}});
			else
				context.emit(event, {{"lane", lane.id}, {"points", points}});
		}

		Json addAutomationPoints(Project& project, CommandContext& context, bool trim)
		{
			const Json& parameters = context.parameters();
			AutomationLane& lane = find(project.automation, parameters.at("lane").get<ObjectId>(), "automation lane");
			const Json& items = parameters.at("points");
			const std::pair<double, double> range = trim ? trimRange(project, lane) : automationRange(project, lane);
			const std::optional<processors::ParameterInfo> parameter =
				trim ? std::nullopt : automatedParameter(project, lane);
			const bool stepped = !trim && (isSwitchAutomation(lane.target.type) || (parameter && parameter->stepped));
			const Track& track = laneTrack(project, lane);
			std::vector<AutomationPoint> points;
			for (size_t i = 0; i < items.size(); ++i)
			{
				AutomationPoint point;
				point.position.base = track.timeBase;
				changePoint(
					project, point, items[i], "points[" + std::to_string(i) + "]", track, range, parameter, stepped);
				points.push_back(point);
			}
			for (AutomationPoint& point : points)
			{
				point.id = project.newId();
				editedPoints(lane, trim)[point.id] = point;
			}
			Json added = pointsJson(points);
			announcePoints(lane, trim, "automationPoint.added", added, context);
			return {{"points", added}};
		}

		// The points of a lane that a command's points name by id, changed as each says, in the command's order.
		std::vector<AutomationPoint> changedPoints(
			const Project& project, AutomationLane& lane, const Json& parameters, bool trim)
		{
			const Json& items = parameters.at("points");
			const std::pair<double, double> range = trim ? trimRange(project, lane) : automationRange(project, lane);
			const std::optional<processors::ParameterInfo> parameter =
				trim ? std::nullopt : automatedParameter(project, lane);
			const bool stepped = !trim && (isSwitchAutomation(lane.target.type) || (parameter && parameter->stepped));
			const Track& track = laneTrack(project, lane);
			const std::map<ObjectId, AutomationPoint>& edited = editedPoints(lane, trim);
			std::vector<AutomationPoint> points;
			for (size_t i = 0; i < items.size(); ++i)
			{
				const auto id = items[i].at("id").get<ObjectId>();
				const auto found = edited.find(id);
				require(found != edited.end(),
					"no " + std::string(trim ? "trim " : "automation ") + "point " + idText(id) +
						" in automation lane " + idText(lane.id));
				AutomationPoint point = found->second;
				changePoint(
					project, point, items[i], "points[" + std::to_string(i) + "]", track, range, parameter, stepped);
				points.push_back(point);
			}
			return points;
		}

		Json setAutomationPoints(Project& project, CommandContext& context, bool trim)
		{
			const Json& parameters = context.parameters();
			AutomationLane& lane = find(project.automation, parameters.at("lane").get<ObjectId>(), "automation lane");
			const std::vector<AutomationPoint> points = changedPoints(project, lane, parameters, trim);
			for (const AutomationPoint& point : points)
				editedPoints(lane, trim)[point.id] = point;
			Json changed = pointsJson(points);
			announcePoints(lane, trim, "automationPoint.changed", changed, context);
			return {{"points", changed}};
		}

		Json removeAutomationPoints(Project& project, CommandContext& context, bool trim)
		{
			const Json& parameters = context.parameters();
			AutomationLane& lane = find(project.automation, parameters.at("lane").get<ObjectId>(), "automation lane");
			const auto ids = parameters.at("points").get<std::vector<ObjectId>>();
			std::map<ObjectId, AutomationPoint>& edited = editedPoints(lane, trim);
			for (const ObjectId id : ids)
				require(edited.count(id) != 0,
					"no " + std::string(trim ? "trim " : "automation ") + "point " + idText(id) +
						" in automation lane " + idText(lane.id));
			for (const ObjectId id : ids)
				edited.erase(id);
			announcePoints(lane, trim, "automationPoint.removed", ids, context);
			return Json::object();
		}

		// Puts points, at least one, on a curve in place of those from the first one's position to the last one's
		// (reference manual p. 877). They get new ids, so that those at one position play in the order given.
		std::vector<AutomationPoint> replaceWithPoints(
			Project& project, std::map<ObjectId, AutomationPoint>& curve, std::vector<AutomationPoint> points)
		{
			std::stable_sort(points.begin(), points.end(),
				[](const AutomationPoint& a, const AutomationPoint& b) { return a.position.value < b.position.value; });
			const int64_t from = points.front().position.value;
			const int64_t to = points.back().position.value;
			for (auto point = curve.begin(); point != curve.end();)
				point = point->second.position.value >= from && point->second.position.value <= to ? curve.erase(point)
																								   : std::next(point);
			for (AutomationPoint& point : points)
			{
				point.id = project.newId();
				curve[point.id] = point;
			}
			return points;
		}

		Json duplicateAutomationPoints(Project& project, CommandContext& context, bool trim)
		{
			const Json& parameters = context.parameters();
			AutomationLane& lane = find(project.automation, parameters.at("lane").get<ObjectId>(), "automation lane");
			std::vector<AutomationPoint> points = changedPoints(project, lane, parameters, trim);
			require(!points.empty(), "give at least one point to copy");
			std::map<ObjectId, AutomationPoint>& curve = editedPoints(lane, trim);
			// As the curve plays them: the copies of points at one position keep their order.
			const auto place = [&curve](const AutomationPoint& point)
			{ return std::make_pair(curve.at(point.id).position.value, point.id); };
			std::stable_sort(points.begin(), points.end(),
				[&place](const AutomationPoint& a, const AutomationPoint& b) { return place(a) < place(b); });
			points = replaceWithPoints(project, curve, std::move(points));
			context.emit("automationLane.changed", {{"lane", toJson(lane)}});
			return {{"points", pointsJson(points)}};
		}

		// Whether an automationPoint command with these parameters edits its lane's trim curve.
		using EditsTrim = std::function<bool(const Project& project, const Json& parameters)>;

		// The points that automationPoint.copy and automationPoint.cut name, of each lane those given or all of them.
		AutomationPointClipboard copyPoints(const Project& project, const Json& parameters, const EditsTrim& editsTrim)
		{
			AutomationPointClipboard clipboard;
			clipboard.sampleRate = project.sampleRate;
			std::set<ObjectId> lanes;
			for (const Json& item : parameters.at("lanes"))
			{
				const auto id = item.at("lane").get<ObjectId>();
				const AutomationLane& lane = find(project.automation, id, "automation lane");
				require(lanes.insert(id).second, "automation lane " + idText(id) + " is given twice");
				const bool trim = editsTrim(project, item);
				const std::map<ObjectId, AutomationPoint>& curve = trim ? lane.trim : lane.points;
				AutomationPointClipboard::Lane copied;
				if (item.contains("points"))
				{
					for (const ObjectId point : item.at("points").get<std::set<ObjectId>>())
					{
						const auto found = curve.find(point);
						require(found != curve.end(),
							"no " + std::string(trim ? "trim " : "automation ") + "point " + idText(point) +
								" in automation lane " + idText(id));
						copied.points.push_back(found->second);
					}
				}
				else
				{
					for (const auto& [pointId, point] : curve)
						copied.points.push_back(point);
				}
				if (copied.points.empty())
					continue;
				std::stable_sort(copied.points.begin(), copied.points.end(),
					[](const AutomationPoint& a, const AutomationPoint& b)
					{ return a.position.value < b.position.value; });
				copied.owner = automationOwner(lane);
				copied.target = lane.target;
				copied.trim = trim;
				copied.stepped = !trim && stepCurve(project, lane);
				std::tie(copied.minimum, copied.maximum) =
					trim ? trimRange(project, lane) : automationRange(project, lane);
				const time::Position& first = copied.points.front().position;
				const time::Samples start = time::toSamples(first, project.tempo, project.sampleRate);
				const time::Ticks startTicks = time::toTicks(first, project.tempo, project.sampleRate);
				if (clipboard.lanes.empty() ||
					std::tie(start, startTicks) < std::tie(clipboard.start, clipboard.startTicks))
				{
					clipboard.start = start;
					clipboard.startTicks = startTicks;
				}
				clipboard.lanes.push_back(std::move(copied));
			}
			require(!clipboard.lanes.empty(), "there are no automation points to copy");
			return clipboard;
		}

		// How many lanes and points the clipboard holds, and what decides where they fit.
		Json pointClipboardInfo(const AutomationPointClipboard& clipboard)
		{
			size_t points = 0;
			bool stepped = true;
			bool trim = true;
			for (const AutomationPointClipboard::Lane& lane : clipboard.lanes)
			{
				points += lane.points.size();
				stepped = stepped && lane.stepped;
				trim = trim && lane.trim;
			}
			return {{"lanes", clipboard.lanes.size()}, {"points", points}, {"stepped", stepped}, {"trim", trim}};
		}

		// The lane of a track or bus (its owner) for a target as automationLane.add takes it, added if it has none.
		AutomationLane& laneOrAdded(Project& project, ObjectId owner, const Json& target, CommandContext& context)
		{
			AutomationLane lane;
			const auto track = project.trackById.find(owner);
			if (track != project.trackById.end())
			{
				lane.track = owner;
				lane.target = automationTarget(project, track->second, target);
			}
			else
			{
				require(busOrNull(project, owner) != nullptr, "no track or bus " + idText(owner));
				lane.bus = owner;
				lane.target = busAutomationTarget(project, busWithId(project, owner), target);
			}
			if (AutomationLane* has = laneOf(project, owner, lane.target))
				return *has;
			lane.id = project.newId();
			context.emit("automationLane.added", {{"lane", toJson(lane)}});
			return project.automation[lane.id] = std::move(lane);
		}

		// A copied value in the range of the lane it goes to. Decibels stay, no further than the range goes; other
		// values keep their place between the parameter's minimum and maximum.
		double pastedValue(const AutomationPointClipboard::Lane& copied, const AutomationTarget& target,
			const std::pair<double, double>& range, double value)
		{
			const auto decibels = [](AutomationTargetType type)
			{ return type == AutomationTargetType::Volume || type == AutomationTargetType::SendLevel; };
			const double span = copied.maximum - copied.minimum;
			if (!(decibels(copied.target.type) && decibels(target.type)) && span > 0.0 &&
				range != std::make_pair(copied.minimum, copied.maximum))
				value = range.first + ((value - copied.minimum) / span * (range.second - range.first));
			return std::clamp(value, range.first, range.second);
		}

		Json pastePoints(
			Project& project, CommandContext& context, const std::shared_ptr<const AutomationPointClipboard>& stored)
		{
			if (stored == nullptr)
				throw CommandError("nothing to paste: copy automation points first");
			const AutomationPointClipboard& clipboard = *stored;
			const Json& parameters = context.parameters();
			const auto cursor = parameters.contains("position")
				? parameters.at("position").get<time::Samples>()
				: context.call("transport.get").at("position").get<time::Samples>();
			require(cursor >= 0, "position must not be negative");
			withinLongest(project, time::TimeBase::Linear, cursor, "position");
			const bool onto = parameters.contains("lane");
			const Json target = parameters.value("target", Json());
			require(!onto || target.is_null(), "give lane or target, not both");
			require((!onto && target.is_null()) || clipboard.lanes.size() == 1,
				"points of several lanes were copied, which only go back onto their own: leave out lane and target");
			require(target.is_null() || target.contains("track") != target.contains("bus"),
				"give either a track or a bus of the target");
			Json pasted = Json::array();
			for (const AutomationPointClipboard::Lane& copied : clipboard.lanes)
			{
				// Else their own lane, by its track or bus and its parameter: it may be gone, as after an undo of the
				// points that added it.
				ObjectId owner = copied.owner;
				Json owned = toJson(copied.target);
				if (!target.is_null())
				{
					owner = target.at(target.contains("bus") ? "bus" : "track").get<ObjectId>();
					owned = target.at("target");
				}
				AutomationLane& lane = onto
					? find(project.automation, parameters.at("lane").get<ObjectId>(), "automation lane")
					: laneOrAdded(project, owner, owned, context);
				require(!copied.trim || lane.target.type == AutomationTargetType::Volume,
					"the points are a trim curve's, and only volume lanes have a trim curve");
				require(!copied.trim || lane.bus == 0, "the points are a trim curve's, and a bus's lane has none");
				const bool stepped = !copied.trim && stepCurve(project, lane);
				require(stepped == copied.stepped,
					stepped ? "the points are a ramp curve's, and the lane has a step curve"
							: "the points are a step curve's, and the lane has a ramp curve");
				const std::pair<double, double> range =
					copied.trim ? trimRange(project, lane) : automationRange(project, lane);
				const std::optional<processors::ParameterInfo> parameter =
					stepped ? automatedParameter(project, lane) : std::nullopt;
				// The points keep their distances in the time base they were copied in, then land in the lane's.
				const time::TimeBase from = copied.points.front().position.base;
				const time::TimeBase to = laneTrack(project, lane).timeBase;
				const auto inBase = [&project](const time::Position& position, time::TimeBase base)
				{ return time::rebase(position, base, project.tempo, project.sampleRate).value; };
				const int64_t start = inBase({time::TimeBase::Linear, cursor}, from);
				std::vector<AutomationPoint> points = copied.points;
				for (AutomationPoint& point : points)
				{
					const int64_t distance = from == time::TimeBase::Musical
						? point.position.value - clipboard.startTicks
						: rescale(point.position.value - clipboard.start, project.sampleRate / clipboard.sampleRate);
					const int64_t at = withinLongest(
						project, from, start + std::max<int64_t>(distance, 0), "the position of a pasted point");
					point.position = {
						to, withinLongest(project, to, inBase({from, at}, to), "the position of a pasted point")};
					point.value = pastedValue(copied, lane.target, range, point.value);
					if (stepped)
						point.value = parameter && parameter->stepped
							? dsp::clampParameterStep(
								  point.value, range.first, range.second, parameter->stepCount, parameter->stepped)
							: std::round(point.value);
				}
				points = replaceWithPoints(project, editedPoints(lane, copied.trim), std::move(points));
				Json ids = Json::array();
				for (const AutomationPoint& point : points)
					ids.push_back(point.id);
				context.emit("automationLane.changed", {{"lane", toJson(lane)}});
				pasted.push_back({{"lane", lane.id}, {"points", std::move(ids)}});
			}
			return {{"lanes", std::move(pasted)}};
		}

		// Automation follows events: when an event or part moves, the automation of its track in the range it covered
		// moves with it and replaces the points where it lands. The points are in the track's time base, like the
		// event's positions.
		void followEvent(Project& project, ObjectId track, const time::Position& fromPosition,
			const time::Position& endPosition, const time::Position& toPosition, CommandContext& context)
		{
			const time::TimeBase base = project.trackById.at(track).timeBase;
			const auto inBase = [&project, base](const time::Position& position)
			{ return time::rebase(position, base, project.tempo, project.sampleRate).value; };
			const int64_t from = inBase(fromPosition);
			const int64_t end = inBase(endPosition);
			const int64_t to = inBase(toPosition);
			if (to == from || end <= from)
				return;
			const int64_t landing = to + (end - from);
			for (auto& [id, lane] : project.automation)
			{
				if (lane.track != track)
					continue;
				// The trim curve moves with the points that move: frozen into them first (#2485).
				const auto within = [from, end](const auto& points)
				{
					return std::any_of(points.begin(), points.end(), [from, end](const auto& entry)
						{ return entry.second.position.value >= from && entry.second.position.value < end; });
				};
				const bool froze = (within(lane.points) || within(lane.trim)) && freezeLaneTrim(project, lane);
				std::vector<AutomationPoint> moving;
				for (const auto& [pointId, point] : lane.points)
					if (point.position.value >= from && point.position.value < end)
						moving.push_back(point);
				if (moving.empty())
				{
					if (froze)
						context.emit("automationLane.changed", {{"lane", toJson(lane)}});
					continue;
				}
				for (auto point = lane.points.begin(); point != lane.points.end();)
				{
					const int64_t at = point->second.position.value;
					const bool moves = at >= from && at < end;
					const bool covered = at >= to && at < landing;
					point = covered && !moves ? lane.points.erase(point) : std::next(point);
				}
				for (const AutomationPoint& point : moving)
					lane.points[point.id].position.value = point.position.value + (to - from);
				context.emit("automationLane.changed", {{"lane", toJson(lane)}});
			}
		}

		// Where an audio event ends, in the time base of its position.
		time::Position eventEnd(const Project& project, const AudioEvent& event)
		{
			const MediaFile& media = project.media.at(project.clips.at(event.clip).media);
			const time::Samples start = time::toSamples(event.position, project.tempo, project.sampleRate);
			const int64_t length = rescale(event.length, project.sampleRate / media.sampleRate);
			return time::rebase(
				{time::TimeBase::Linear, start + length}, event.position.base, project.tempo, project.sampleRate);
		}

		// A plugin id that names an instrument the selectors offer: known from a scan, an instrument, not hidden and
		// in its kind's active collection. In the safe mode, where third-party plugins are deactivated, none plays
		// (#73). Built-in instruments are checked against the processors instead (route). Throws if the id can't play.
		void requireInstrumentPlugin(
			const plugins::PluginManager& manager, const plugins::HostManager& hosts, const std::string& id)
		{
			require(isPluginId(id), "no built-in processor " + id);
			require(!hosts.deactivated(), "third-party plugins are deactivated: GNUbase started in safe mode");
			require(manager.ref(id).has_value(), "no plugin " + id);
			require(manager.isInstrument(id), id + " is not an instrument");
			require(!manager.hidden(id), id + " is hidden");
			require(manager.inActiveCollection(id), id + " is not in the active collection");
		}

		// An instrument a track can play: a built-in one, an external instrument that is set up, or a plugin
		// instrument the selectors offer (#73, #1867).
		void requireInstrument(const Engine& engine, const plugins::PluginManager& manager,
			const plugins::HostManager& hosts, const std::string& id)
		{
			if (const processors::BuiltinInfo* info = processors::findBuiltin(id))
			{
				require(info->instrument, id + " is not an instrument");
				return;
			}
			if (const std::optional<std::string> external = externalInstrumentName(id))
			{
				require(engine.setting("audio.externalInstruments").contains(*external),
					"there is no external instrument " + *external);
				return;
			}
			requireInstrumentPlugin(manager, hosts, id);
		}

		// The input, output and instrument in the parameters, if any, for channel.set and track.add.
		void route(const Project& project, const Channel& channel, Channel& changed, const Json& parameters)
		{
			const TrackType type = project.trackById.at(channel.track).type;
			if (parameters.contains("input"))
			{
				changed.input = parameters.at("input").get<ObjectId>();
				require(type == TrackType::Audio || changed.input == 0, "only audio tracks have an input");
				// An audio track records what an input bus brings in, and what an output bus, a group or an effect
				// channel plays, such as a downmix of the tracks routed to a group (reference manual pp. 472-473).
				require(changed.input == 0 || isInputSource(project, changed.input),
					"input must be an input bus, an output bus, a group or an effect channel");
				changed.inputChannel.reset(); // the whole input, unless the command says a channel of it
			}
			if (const auto single = parameters.find("inputChannel"); single != parameters.end())
			{
				// A mono track can take one channel of a stereo or surround input bus (reference manual p. 472).
				changed.inputChannel = single->is_null() ? std::nullopt : std::optional(single->get<int>());
				require(!changed.inputChannel || singleInputChannel(project, changed),
					"inputChannel must be null or, on a mono audio track, a channel of its input bus, counted from 0");
			}
			if (parameters.contains("output"))
			{
				changed.output = parameters.at("output").get<ObjectId>();
				// With the input above, as the command leaves both: an output bus's audio can reach the input.
				checkOutput(project, changed, changed.output, &changed,
					routeSideChainInput(project, changed.output, 0, parameters, "output", "outputSideChainInput"));
				if (changed.output != 0)
					changed.midiPort.clear();
			}
			if (parameters.contains("midiPort"))
			{
				changed.midiPort = parameters.at("midiPort").get<std::string>();
				require(type == TrackType::Midi || changed.midiPort.empty(), "only MIDI channels play to a MIDI port");
				require(changed.midiPort.empty() || changed.output == 0 || !parameters.contains("output"),
					"a MIDI channel plays to an instrument or to a MIDI port, not both");
				if (!changed.midiPort.empty())
					changed.output = 0;
			}
			setOutputSideChainInput(project, changed, parameters);
			if (parameters.contains("instrument"))
			{
				changed.instrument = parameters.at("instrument").get<std::string>();
				require(hostsInstrument(type) || changed.instrument.empty(),
					"only an instrument track's or rack return's channel plays an instrument");
				require(changed.instrument.empty() || changed.instrumentOutput.channel == 0,
					"channel " + idText(changed.id) + " plays an output of another instrument");
				if (!changed.instrument.empty())
				{
					const processors::BuiltinInfo* info = processors::findBuiltin(changed.instrument);
					if (info != nullptr)
						require(info->instrument, changed.instrument + " is not an instrument");
					else
						require(isPluginId(changed.instrument), "no built-in processor " + changed.instrument);
				}
				// Another loaded instrument starts active, with its parameters at their defaults, and loses the
				// side-chain connections of the instrument it replaces.
				if (changed.instrument != channel.instrument)
				{
					if (!changed.instrument.empty())
						changed.instrumentActive = true;
					changed.instrumentBypass = false;
					changed.program.reset(); // a patch of the external instrument it replaces
					changed.bank.reset();
					changed.instrumentParameters.clear();
					changed.clearInstrumentSideChain();
					changed.instrumentState.reset();
					changed.sample = 0;        // only the sampler plays one
					changed.settingsB = false; // the new instrument starts with bank A
					changed.otherParameters.reset();
					changed.otherInstrumentState.reset();
					changed.pads.clear(); // and only the drum machine has pads (#182)
				}
			}
			// The audio a track records may not come back to it, as no output may, and the command's own changes count:
			// this track may not play into what it records from, through an output or a send, on or off.
			if (parameters.contains("input") || parameters.contains("output"))
				require(changed.input == 0 || !routingLoops(project, changed.input, changed.id, &changed),
					"recording channel " + idText(changed.input) + " into " + idText(changed.id) +
						" would make a loop");
		}

		// A new track's time base without one given: the user setting editing.defaultTimeBase (reference manual
		// p. 230) for tracks that hold events, parts, markers or automation.
		time::TimeBase defaultTimeBase(const Project& project, TrackType type, CommandContext& context)
		{
			if (type == TrackType::Folder || type == TrackType::Ruler || type == TrackType::Tempo ||
				type == TrackType::Signature)
				return time::TimeBase::Musical;
			const std::string setting =
				context.call("settings.get", {{"key", "editing.defaultTimeBase"}}).at("value").get<std::string>();
			const bool linear =
				setting == "followTimeFormat" ? project.setup.timeFormat != "barsBeats" : setting == "linear";
			return linear ? time::TimeBase::Linear : time::TimeBase::Musical;
		}

		// Commands.

		Json addTrack(ProjectModel& model, Project& project, CommandContext& context);

		// The project's Group or FX folder (reference manual pp. 150-152): the first folder named so at the top level,
		// added at its end if there is none.
		// ponytail: found by name, so a renamed folder gets a new one; a flag on the track if that matters.
		ObjectId projectFolder(ProjectModel& model, Project& project, const std::string& name, CommandContext& context)
		{
			for (const ObjectId id : project.tracks)
				if (const Track& track = project.trackById.at(id);
					track.type == TrackType::Folder && track.name == name)
					return id;
			const Json parameters = {{"type", "folder"}, {"name", name}};
			CommandContext inner(parameters, &context);
			return addTrack(model, project, inner).at("track").at("id").get<ObjectId>();
		}

		// Group Track to Selected Tracks and Effect Track to Selected Tracks (reference manual pp. 546, 554): the
		// tracks play into a new group channel, or send to a new effect channel with the given send, or else their
		// first send without a destination, at the user setting audio.defaultSendLevel. Those that can't be routed
		// are left out: tracks without an audio channel (MIDI, marker and ruler tracks, folders without a group
		// channel, whose tracks are meant only when they are selected themselves), without send tracks with no free
		// send, and tracks whose routing would close a loop, such as the group channel of the folder that the new
		// track goes into.
		void routeTo(Project& project, const Channel& added, const Json& parameters, CommandContext& context)
		{
			const TrackType type = project.trackById.at(added.track).type;
			int64_t number = 0;
			if (parameters.contains("send"))
			{
				require(type == TrackType::Effect, "only effect tracks take a send");
				number = parameters.at("send").get<int64_t>();
				requireRange(number, 1, static_cast<int64_t>(g_maxSends), "send");
			}
			const double level =
				std::clamp(context.call("settings.get", {{"key", "audio.defaultSendLevel"}}).at("value").get<double>(),
					g_minChannelVolume, project.maxVolume);
			std::set<ObjectId> seen;
			for (const Json& item : parameters.at("tracks"))
			{
				const auto id = item.get<ObjectId>();
				require(seen.insert(id).second, "tracks lists track " + idText(id) + " twice");
				const Track& track = find(project.trackById, id, "track");
				const auto source = project.channels.find(track.channel);
				if (source == project.channels.end() || source->second.format == ChannelFormat::None)
					continue;
				Channel& channel = source->second;
				if (loops(project, channel.id, added.id))
					continue;
				if (type == TrackType::Group)
				{
					checkOutput(project, channel, added.id);
					channel.output = added.id;
					channel.directRouting.sideChainInputs[0] = 0;
				}
				else
				{
					// A pointer, not an iterator: std::array's iterator is a pointer only in some libraries.
					Send* send = number > 0 ? &channel.sends.at(static_cast<std::size_t>(number - 1)) : nullptr;
					for (Send& candidate : channel.sends)
					{
						if (send == nullptr && candidate.destination == 0)
						{
							send = &candidate;
						}
					}
					if (send == nullptr)
						continue;
					*send = {added.id, true, level, false};
				}
				context.emit("channel.changed", {{"channel", toJson(channel)}});
			}
		}

		// Add VCA Track to Selected Tracks (reference manual p. 517): the tracks' channels go into a new link group
		// that the new VCA fader controls. Tracks without a channel, such as folders without a group channel, are left
		// out. Link groups don't link the selection yet, which the reference turns off for such a group.
		void linkToVca(Project& project, ObjectId vca, const Json& tracks, CommandContext& context)
		{
			Json channels = Json::array();
			std::set<ObjectId> seen;
			for (const Json& item : tracks)
			{
				const auto id = item.get<ObjectId>();
				require(seen.insert(id).second, "tracks lists track " + idText(id) + " twice");
				const Track& track = find(project.trackById, id, "track");
				if (project.channels.count(track.channel) != 0)
					channels.push_back(track.channel);
			}
			if (channels.empty())
				return;
			const Json parameters = {{"channels", std::move(channels)}, {"vca", vca}};
			CommandContext inner(parameters, &context);
			addLinkGroup(project, inner);
		}

		// A MIDI or instrument track's Event Type (track.add and track.set eventType, #1122).
		void setEventType(Track& track, const Json& parameters)
		{
			if (!parameters.contains("eventType"))
				return;
			track.patternEvents = parameters.at("eventType").get<std::string>() == "pattern";
			require(!track.patternEvents || track.type == TrackType::Midi || track.type == TrackType::Instrument,
				"only MIDI and instrument tracks have pattern events as their event type");
		}

		Json addTrack(ProjectModel& model, Project& project, CommandContext& context)
		{
			const Json& parameters = context.parameters();
			const TrackType type = trackType(parameters.at("type").get<std::string>());
			ObjectId parent = folderParent(project, parameters);
			if (parameters.value("projectFolder", false))
			{
				const std::map<TrackType, const char*> folders = {
					{TrackType::Group, "Group"}, {TrackType::Effect, "FX"}, {TrackType::Vca, "VCA"}};
				const auto folder = folders.find(type);
				require(folder != folders.end(),
					"only group, effect and VCA tracks go into the project's Group, FX and VCA folders");
				require(parent == 0, "a track in the project's folder has no other parent");
				parent = projectFolder(model, project, folder->second, context);
			}
			const size_t index = insertIndex(parameters, siblings(project, parent));
			const bool groupChannel = parameters.value("groupChannel", false);
			require(!groupChannel || type == TrackType::Folder, "only folder tracks have an optional group channel");
			if (type == TrackType::Marker)
			{
				require(parent == 0, "marker tracks can't be inside a folder");
				require(countTracks(project, TrackType::Marker) < g_maxMarkerTracks,
					"a project has at most " + std::to_string(g_maxMarkerTracks) + " marker tracks");
			}
			if (type == TrackType::Tempo)
			{
				require(parent == 0, "the tempo track can't be inside a folder");
				require(countTracks(project, TrackType::Tempo) == 0, "a project has one tempo track at most");
			}
			if (type == TrackType::Signature)
			{
				require(parent == 0, "the signature track can't be inside a folder");
				require(countTracks(project, TrackType::Signature) == 0, "a project has one signature track at most");
			}
			if (type == TrackType::Arranger)
			{
				require(parent == 0, "the arranger track can't be inside a folder");
				require(countTracks(project, TrackType::Arranger) == 0, "a project has one arranger track at most");
			}
			if (type == TrackType::Transpose)
			{
				require(parent == 0, "the transpose track can't be inside a folder");
				require(countTracks(project, TrackType::Transpose) == 0, "a project has one transpose track at most");
			}
			if (type == TrackType::Chord)
			{
				require(parent == 0, "the chord track can't be inside a folder");
				require(countTracks(project, TrackType::Chord) == 0, "a project has one chord track at most");
			}
			if (type == TrackType::Video)
			{
				require(countTracks(project, TrackType::Video) < g_maxVideoTracks,
					"a project has at most " + std::to_string(g_maxVideoTracks) + " video tracks");
			}
			const bool hasChannel =
				(type != TrackType::Folder && type != TrackType::Marker && type != TrackType::Ruler &&
					type != TrackType::Tempo && type != TrackType::Signature && type != TrackType::Arranger &&
					type != TrackType::Transpose && type != TrackType::Chord && type != TrackType::Video) ||
				groupChannel;
			const bool hasAudio = hasChannel && type != TrackType::Midi && type != TrackType::Vca;
			require(type != TrackType::Vca ||
					(!parameters.contains("input") && !parameters.contains("output") &&
						!parameters.contains("outputSideChainInput") && !parameters.contains("instrument")),
				"a VCA track has no input, output or instrument");
			require(hasAudio || (!parameters.contains("channels") && !parameters.contains("format")),
				"this track has no audio channels");
			require(hasChannel ||
					(!parameters.contains("input") && !parameters.contains("inputChannel") &&
						!parameters.contains("output") && !parameters.contains("outputSideChainInput") &&
						!parameters.contains("instrument")),
				"this track has no channel");
			requireRuler(type, parameters);
			const ChannelFormat format =
				hasAudio ? channelFormat(parameters, ChannelFormat::Stereo) : ChannelFormat::None;

			Track track;
			track.id = project.newId();
			track.type = type;
			track.name = parameters.value("name", defaultTrackName(project, type));
			track.color =
				parameters.contains("color") ? color(parameters, {}) : newTrackColor(project, parent, index, context);
			track.timeBase = parameters.contains("timeBase")
				? timeBaseFromName(parameters.at("timeBase").get<std::string>())
				: defaultTimeBase(project, type, context);
			track.parent = parent;
			setEventType(track, parameters);
			if (type == TrackType::Ruler)
			{
				track.timeFormat = parameters.value("timeFormat", g_rulerTimeFormats[0]);
				setTimeOffset(project, track, parameters, context);
			}

			// New tracks play through the main output, or through the group channel of the folder they are added to.
			std::optional<Channel> channel;
			if (hasChannel)
			{
				channel = Channel{project.newId(), track.id, format, 0, 0, {}, 0.0, 0.0};
				if (hasAudio)
				{
					channel->output = folderOutput(project, parent);
					const bool link =
						context.call("settings.get", {{"key", "audio.linkSendPanners"}}).at("value").get<bool>();
					for (Send& send : channel->sends)
						send.linkPan = link;
				}
				if (type == TrackType::Audio)
				{
					const auto mainInput = std::find_if(project.busses.begin(), project.busses.end(),
						[](const Bus& bus) { return bus.direction == BusDirection::Input; });
					if (mainInput != project.busses.end())
						channel->input = mainInput->id;
				}
				if (type == TrackType::Midi || type == TrackType::Instrument)
					channel->latencyCompensation =
						context.call("settings.get", {{"key", "midi.latencyCompensationDefault"}})
							.at("value")
							.get<bool>();
				track.channel = channel->id;
				project.channels[channel->id] = *channel;
			}
			std::vector<ObjectId>& list = siblings(project, parent);
			list.insert(list.begin() + static_cast<std::ptrdiff_t>(index), track.id);
			project.trackById[track.id] = track;
			if (type == TrackType::Arranger && project.arranger.chains.empty())
			{
				project.arranger.chains.push_back({project.newId(), "Chain 1", {}});
				context.emit("arranger.changed", arrangerJson(project));
			}
			// Routing is checked with the track in place; a failure restores the project.
			if (channel)
			{
				route(project, *channel, project.channels.at(channel->id), parameters);
				channel = project.channels.at(channel->id);
			}
			// A track that plays an instrument from the start gets its default quick controls (p. 1007); a hosted
			// instrument's arrive once its plugin reports its parameters.
			if (assignDefaultQuickControls(model, project, project.trackById.at(track.id)))
				model.markDefaultQuickControlsPending(track.id);

			Json result = {{"track", toJson(project.trackById.at(track.id))},
				{"channel", channel ? toJson(*channel) : Json(nullptr)}};
			context.emit("track.added", result);
			if (type == TrackType::Marker) // a new marker track is the active one
				activateMarkerTrack(project, track.id, context);
			if (parameters.contains("tracks") && channel && (type == TrackType::Group || type == TrackType::Effect))
			{
				routeTo(project, *channel, parameters, context);
				return result;
			}
			require(!parameters.contains("send"),
				type == TrackType::Effect ? "send needs tracks: the tracks that send to the new effect track"
										  : "only effect tracks take a send");
			if (parameters.contains("tracks") && channel && type == TrackType::Vca)
			{
				linkToVca(project, channel->id, parameters.at("tracks"), context);
				return result;
			}
			// Move Selected Tracks to New Folder (p. 223).
			if (parameters.contains("tracks"))
			{
				require(type == TrackType::Folder, "only folders, group, effect and VCA tracks take tracks");
				for (const Json& moved : parameters.at("tracks"))
				{
					const auto id = moved.get<ObjectId>();
					require(find(project.trackById, id, "track").parent != track.id,
						"tracks lists track " + idText(id) + " twice");
					moveInto(project, id, track.id,
						static_cast<int64_t>(project.trackById.at(track.id).children.size()), context);
				}
			}
			return result;
		}

		Json createRackInstrument(ProjectModel& model, Project& project, CommandContext& context, const Engine& engine,
			const plugins::PluginManager& manager, const plugins::HostManager& hosts)
		{
			const Json& parameters = context.parameters();
			const std::string instrument = parameters.at("instrument").get<std::string>();
			requireInstrument(engine, manager, hosts, instrument);
			const processors::BuiltinInfo* info = processors::findBuiltin(instrument);
			const std::optional<std::string> external = externalInstrumentName(instrument);
			std::string title = parameters.value("name", std::string());
			if (title.empty())
			{
				if (info != nullptr)
					title = info->name;
				else if (external)
					title = *external;
				else
					title = manager.entry(instrument).value("name", instrument);
			}
			const auto make = [&](const Json& arguments)
			{
				CommandContext inner(arguments, &context);
				return addTrack(model, project, inner);
			};
			const ObjectId root = projectFolder(model, project, "Rack Instruments", context);
			const ObjectId folder =
				make({{"type", "folder"}, {"name", title}, {"parent", root}}).at("track").at("id").get<ObjectId>();
			Json arguments = {
				{"type", "rackInstrument"}, {"name", title}, {"instrument", instrument}, {"parent", folder}};
			if (parameters.contains("output"))
				arguments["output"] = parameters.at("output");
			Json result = make(arguments);
			result["folder"] = folder;
			result["midiTrack"] = 0;
			if (parameters.value("midiTrack", true))
				result["midiTrack"] =
					make({{"type", "midi"}, {"name", title}, {"output", result.at("channel").at("id")}})
						.at("track")
						.at("id");
			return result;
		}

		// Disconnects every channel whose input, output or send destination is one of the given objects.
		void disconnect(Project& project, std::vector<ObjectId> gone, CommandContext& context)
		{
			// Removing a group/effect channel also removes its child destinations in the same undo step.
			for (const Bus& bus : project.busses)
				if (bus.parent != 0 && std::find(gone.begin(), gone.end(), bus.parent) != gone.end())
				{
					gone.push_back(bus.id);
					context.emit("bus.removed", {{"bus", bus.id}});
				}
			const auto isGone = [&gone](ObjectId id) { return std::find(gone.begin(), gone.end(), id) != gone.end(); };
			project.busses.erase(std::remove_if(project.busses.begin(), project.busses.end(),
									 [&isGone](const Bus& bus) { return isGone(bus.id); }),
				project.busses.end());
			for (auto lane = project.automation.begin(); lane != project.automation.end();)
				lane = isGone(lane->second.bus) ? project.automation.erase(lane) : std::next(lane);
			for (Bus& bus : project.busses)
			{
				std::vector<SideChainSource>& sources = bus.stripSideChain;
				const auto end = std::remove_if(sources.begin(), sources.end(),
					[&isGone](const SideChainSource& source) { return isGone(source.channel); });
				if (end == sources.end())
					continue;
				sources.erase(end, sources.end());
				context.emit("bus.changed", {{"bus", toJson(bus)}});
			}
			// An output bus's plugins go with it, as a track's do with its channel (#2911).
			for (auto slot = project.slots.begin(); slot != project.slots.end();)
				slot = isGone(slot->second.channel) ? project.slots.erase(slot) : std::next(slot);
			for (auto& [id, channel] : project.channels)
			{
				const bool input = channel.input != 0 && isGone(channel.input);
				const bool routes =
					dropDestinations(channel, [&isGone](ObjectId to, uint32_t /*input*/) { return isGone(to); });
				bool send = false;
				for (midi::EffectSlot& slot : channel.midiSends.slots)
					if (slot.output != 0 && isGone(slot.output))
					{
						slot.output = 0;
						send = true;
					}
				bool sideChain = false;
				for (auto* sources : {&channel.instrumentSideChain, &channel.stripSideChain})
				{
					const auto end = std::remove_if(sources->begin(), sources->end(),
						[&isGone](const SideChainSource& source) { return isGone(source.channel); });
					sideChain = sideChain || end != sources->end();
					sources->erase(end, sources->end());
				}
				if (input)
				{
					channel.input = 0;
					channel.inputChannel.reset();
				}
				const bool instrument =
					channel.instrumentOutput.channel != 0 && isGone(channel.instrumentOutput.channel);
				if (instrument)
				{
					channel.instrumentOutput = {};
					if (const auto output = project.trackById.find(channel.track);
						output != project.trackById.end() && output->second.frozen)
					{
						output->second.frozen.reset();
						context.emit("track.changed", {{"track", toJson(output->second)}});
					}
				}
				if (input || routes || send || sideChain || instrument)
					context.emit("channel.changed", {{"channel", toJson(channel)}});
			}
			// A slot's split output to a channel that goes is turned off, like a send's destination (#638), and its
			// side-chain sources from channels that go are removed (#74).
			for (auto& [id, slot] : project.slots)
			{
				const size_t sources = slot.sideChain.size();
				std::vector<SideChainSource>& sideChain = slot.sideChain;
				sideChain.erase(std::remove_if(sideChain.begin(), sideChain.end(),
									[&isGone](const SideChainSource& source) { return isGone(source.channel); }),
					sideChain.end());
				const bool splitGone = (slot.splitLeft != 0 && isGone(slot.splitLeft)) ||
					(slot.splitRight != 0 && isGone(slot.splitRight));
				if (!splitGone && sideChain.size() == sources)
					continue;
				if (splitGone)
				{
					slot.splitLeft = 0;
					slot.splitRight = 0;
				}
				context.emit("plugin.changed", {{"slot", toJson(slot)}});
			}
			removeFromLinkGroups(project, gone, context);
		}

		// Turns a folder's group channel on or off (reference manual pp. 222, 224): a new one plays through the
		// folder's own folder output; the tracks inside follow it. Without it, the folder's automation and modulators
		// go and the channels routed to it from outside are disconnected.
		void setGroupChannel(Project& project, Track& folder, bool on, CommandContext& context)
		{
			require(folder.type == TrackType::Folder, "only folder tracks have an optional group channel");
			if (on == (folder.channel != 0))
				return;
			const std::map<ObjectId, ObjectId> outputs = folderOutputs(project, folder.id);
			if (on)
			{
				const Channel channel{project.newId(), folder.id, ChannelFormat::Stereo, 0,
					folderOutput(project, folder.parent), {}, 0.0, 0.0};
				project.channels[channel.id] = channel;
				folder.channel = channel.id;
				// The folder's own mute and solo (#2726) become its channel's.
				Channel& added = project.channels.at(channel.id);
				added.mute = std::exchange(folder.mute, false);
				added.solo = std::exchange(folder.solo, false);
				context.emit("channel.added", {{"channel", toJson(added)}});
				reroute(project, outputs, context);
				return;
			}
			const ObjectId gone = std::exchange(folder.channel, 0);
			folder.mute = project.channels.at(gone).mute;
			folder.solo = project.channels.at(gone).solo;
			replaceSlots(project, context, gone, {}); // its plugins go with it, and the routes to them
			project.channels.erase(gone);
			context.emit("channel.removed", {{"channel", gone}});
			for (auto lane = project.automation.begin(); lane != project.automation.end();)
			{
				if (lane->second.track != folder.id)
				{
					++lane;
					continue;
				}
				context.emit("automationLane.removed", {{"lane", lane->first}});
				lane = project.automation.erase(lane);
			}
			if (modulatorTrackRemoved(project, folder.id))
				context.emit("modulators.changed", Json{{"modulators", modulatorsJson(project)}});
			reroute(project, outputs, context);
			disconnect(project, {gone}, context);
		}

		// Track::recordFolder for a folder that track.set gives (reference manual p. 343).
		std::string recordFolderFrom(const std::string& given, const std::filesystem::path& projectFolder)
		{
			if (given.empty())
				return given;
			std::filesystem::path folder = std::filesystem::u8path(given);
			if (!folder.is_absolute())
			{
				require(!projectFolder.empty() && !files::isForeignPath(folder),
					"the record folder must be an absolute path, or relative to the project's folder if it has one");
				folder = projectFolder / folder;
			}
			folder = folder.lexically_normal();
			if (!projectFolder.empty())
				if (const std::filesystem::path inside = folder.lexically_relative(projectFolder);
					!inside.empty() && *inside.begin() != std::filesystem::path("..") && !files::isForeignPath(inside))
					return inside.generic_u8string(); // it goes where the project's folder goes
			return folder.u8string();
		}

		Json setTrack(Project& project, CommandContext& context, const std::filesystem::path& projectFolder)
		{
			const Json& parameters = context.parameters();
			Track& track = find(project.trackById, parameters.at("track").get<ObjectId>(), "track");
			const std::string newColor = color(parameters, track.color);
			requireRuler(track.type, parameters);
			if (parameters.contains("name"))
				track.name = parameters.at("name").get<std::string>();
			track.color = newColor;
			track.timeFormat = parameters.value("timeFormat", track.timeFormat);
			if (parameters.contains("picture"))
			{
				// Absolute, so that the mixer finds it wherever it looks from (saveDawProject keeps it with the file).
				const std::string picture = parameters.at("picture").get<std::string>();
				track.picture = picture.empty()
					? picture
					: std::filesystem::absolute(std::filesystem::u8path(picture)).lexically_normal().u8string();
			}
			if (parameters.contains("recordFolder"))
			{
				require(track.type == TrackType::Audio, "only audio tracks have a record folder");
				track.recordFolder = recordFolderFrom(parameters.at("recordFolder").get<std::string>(), projectFolder);
			}
			if (parameters.contains("drumMap"))
			{
				track.drumMap = parameters.at("drumMap").get<ObjectId>();
				require(track.drumMap == 0 || track.type == TrackType::Midi || track.type == TrackType::Instrument,
					"only MIDI and instrument tracks have a drum map");
				require(track.drumMap == 0 || project.drumMaps.count(track.drumMap) != 0,
					"no drum map " + std::to_string(track.drumMap));
			}
			if (parameters.contains("nameList"))
			{
				track.nameList = parameters.at("nameList").get<std::string>();
				require(
					track.nameList == "none" || track.type == TrackType::Midi || track.type == TrackType::Instrument,
					"only MIDI and instrument tracks have a name list");
			}
			if (parameters.contains("pitchbendGrid"))
			{
				require(track.type == TrackType::Midi || track.type == TrackType::Instrument,
					"only MIDI and instrument tracks have a pitchbend grid");
				const Json& grid = parameters.at("pitchbendGrid");
				PitchbendGrid next = track.pitchbendGrid;
				if (grid.contains("show"))
					next.show = grid.at("show").get<bool>();
				if (grid.contains("snap"))
					next.snap = grid.at("snap").get<bool>();
				if (grid.contains("up"))
				{
					const int64_t up = grid.at("up").get<int64_t>();
					require(up >= 1 && up <= 96, "pitchbendGrid.up must be 1 to 96 semitones");
					next.up = static_cast<int>(up);
				}
				if (grid.contains("down"))
				{
					const int64_t down = grid.at("down").get<int64_t>();
					// The lower range is bends down, -1 to -96 semitones (p. 1175).
					require(down >= -96 && down <= -1, "pitchbendGrid.down must be -96 to -1 semitones");
					next.down = static_cast<int>(down);
				}
				if (grid.contains("link"))
					next.link = grid.at("link").get<bool>();
				// Link (p. 1175): with it on, the ranges stay symmetric: an up range given sets the down one to its
				// opposite, else a down range given sets the up one.
				if (next.link)
				{
					if (grid.contains("up"))
						next.down = -next.up;
					else if (grid.contains("down"))
						next.up = -next.down;
				}
				// Activating Snap Pitchbend Events also activates Show Semitones Grid (p. 1174), unless the same
				// command says otherwise.
				if (next.snap && !grid.contains("show"))
					next.show = true;
				track.pitchbendGrid = next;
			}
			if (parameters.contains("dynamicsMapping"))
			{
				require(track.type == TrackType::Midi || track.type == TrackType::Instrument,
					"only MIDI and instrument tracks have a dynamics mapping");
				try
				{
					track.dynamicsMapping =
						midi::changedDynamicsMapping(track.dynamicsMapping, parameters.at("dynamicsMapping"));
				}
				catch (const std::invalid_argument& problem)
				{
					throw CommandError(problem.what());
				}
			}
			if (parameters.contains("articulationMap"))
			{
				track.articulationMap = parameters.at("articulationMap").get<ObjectId>();
				require(
					track.articulationMap == 0 || track.type == TrackType::Midi || track.type == TrackType::Instrument,
					"only MIDI and instrument tracks have an articulation map");
				require(track.articulationMap == 0 || project.articulationMaps.count(track.articulationMap) != 0,
					"no articulation map " + std::to_string(track.articulationMap));
			}
			if (parameters.contains("enabled"))
			{
				const bool enabled = parameters.at("enabled").get<bool>();
				require(enabled || canDisable(track.type), "only audio, instrument and MIDI tracks can be disabled");
				track.enabled = enabled;
			}
			if (parameters.contains("timeBase"))
			{
				const time::TimeBase base = timeBaseFromName(parameters.at("timeBase").get<std::string>());
				if (base != track.timeBase)
					rebaseTrack(project, track, base, context);
			}
			setTimeOffset(project, track, parameters, context); // in the new time base
			if (parameters.contains("groupChannel"))
				setGroupChannel(project, track, parameters.at("groupChannel").get<bool>(), context);
			if (parameters.contains("mute") || parameters.contains("solo"))
			{
				require(track.type == TrackType::Folder ||
						(track.type == TrackType::Video && parameters.contains("mute") && !parameters.contains("solo")),
					"only folder tracks have their own mute and solo, and video tracks a mute");
				require(track.channel == 0, "a folder with a group channel mutes and solos with the channel");
				track.mute = parameters.value("mute", track.mute);
				if (track.type == TrackType::Folder)
					track.solo = parameters.value("solo", track.solo);
			}
			if (parameters.contains("groupEditing"))
			{
				require(track.type == TrackType::Folder, "only folder tracks have group editing");
				track.groupEditing = parameters.at("groupEditing").get<bool>();
			}
			if (parameters.contains("lock"))
			{
				require(canLock(track.type),
					"only audio, instrument, MIDI, group, effect, tempo, signature and video tracks have a lock");
				track.lock = parameters.at("lock").get<bool>();
			}
			if (parameters.contains("showClickPatterns"))
			{
				require(track.type == TrackType::Signature, "only the signature track shows click patterns");
				track.showClickPatterns = parameters.at("showClickPatterns").get<bool>();
			}
			if (parameters.contains("showThumbnails"))
			{
				require(track.type == TrackType::Video, "only video tracks show thumbnails");
				track.showThumbnails = parameters.at("showThumbnails").get<bool>();
			}
			if (parameters.contains("showFrameNumbers"))
			{
				require(track.type == TrackType::Video, "only video tracks show frame numbers");
				track.showFrameNumbers = parameters.at("showFrameNumbers").get<bool>();
			}
			if (parameters.contains("writeAutomation"))
			{
				require(track.channel != 0, "only tracks with a channel write automation");
				track.writeAutomation = parameters.at("writeAutomation").get<bool>();
				// Turning Write Automation on turns reading on for the track's existing lanes (reference manual p.
				// 871), in this undo step, and passes it on to linked tracks' lanes as automationLane.set does.
				if (track.writeAutomation)
					for (auto& entry : project.automation)
					{
						AutomationLane& lane = entry.second;
						if (lane.track != track.id || lane.read)
							continue;
						lane.read = true;
						const Json changed = {{"lane", toJson(lane)}};
						passReadWriteOn(project, lane, true, context);
						context.emit("automationLane.changed", changed);
					}
			}
			if (parameters.contains("trimAutomation"))
			{
				require(track.channel != 0, "only tracks with a channel trim automation");
				track.trimAutomation = parameters.at("trimAutomation").get<bool>();
			}
			if (parameters.contains("soloLanes"))
			{
				require(hasLanes(track.type), "only audio, instrument and MIDI tracks have lanes");
				track.soloLanes = soloLanesFromJson(parameters.at("soloLanes"));
			}
			setEventType(track, parameters);
			Json result = {{"track", toJson(track)}};
			context.emit("track.changed", result);
			if (track.type == TrackType::Folder && parameters.contains("color"))
				paint(project, track.id, folderColor(project, track.id, context), false, context);
			return result;
		}

		// Copies a track with its channel, events, parts, markers, video events and automation, and the tracks inside
		// it, into the folder parent; returns the copy, not yet among parent's tracks. channels, slots and groups map
		// each copied channel, slot and group of events (#2908) to its copy. The copied hosted plugins get the
		// originals' states.
		ObjectId copyTrack(Project& project, ObjectId id, ObjectId parent, std::map<ObjectId, ObjectId>& channels,
			std::map<ObjectId, ObjectId>& slots, std::map<ObjectId, ObjectId>& groups,
			const plugins::SlotInstances::LiveStates& states, std::vector<std::pair<std::string, Json>>& added)
		{
			const auto ownGroup = [&project, &groups](auto& copied)
			{
				if (copied.group == 0)
					return;
				const auto [group, isNew] = groups.try_emplace(copied.group, 0);
				if (isNew)
					group->second = project.newId();
				copied.group = group->second;
			};
			const Track& source = project.trackById.at(id);
			if (source.type == TrackType::Video)
				require(countTracks(project, TrackType::Video) < g_maxVideoTracks,
					"a project has at most " + std::to_string(g_maxVideoTracks) + " video tracks");
			Track copy = source;
			copy.id = project.newId();
			copy.parent = parent;
			// A copy follows the chord track as its original does.
			if (const auto follow = project.chords.follow.find(id); follow != project.chords.follow.end())
			{
				ChordFollow settings = follow->second;
				project.chords.follow[copy.id] = std::move(settings);
				added.emplace_back("chord.changed", Json());
			}
			copy.children.clear();
			// Its patterns, those no pattern event plays too, which its copied pattern events play, in its other
			// versions too.
			std::map<ObjectId, ObjectId> patterns;
			std::vector<Pattern> copiedPatterns;
			for (const auto& [patternId, pattern] : project.patterns)
				if (pattern.track == id)
				{
					copiedPatterns.push_back(pattern);
					patterns[patternId] = project.newId();
				}
			for (TrackVersion& version : copy.versions)
			{
				version = copyVersion(project, version, copy.id, patterns);
				std::for_each(version.audioEvents.begin(), version.audioEvents.end(), ownGroup);
				std::for_each(version.audioParts.begin(), version.audioParts.end(), ownGroup);
				std::for_each(version.midiParts.begin(), version.midiParts.end(), ownGroup);
			}
			if (copy.channel != 0)
			{
				Channel channel = project.channels.at(copy.channel);
				if (const auto live = states.find(channel.id); live != states.end())
					live->second.store(channel.instrument, channel.instrumentState, channel.instrumentParameters);
				channel.id = project.newId();
				channel.track = copy.id;
				// The copy's side-chain connections stay with the source channel (#74).
				channel.clearInstrumentSideChain();
				channel.stripSideChain.clear();
				channel.instrumentOutput = {}; // duplicateTrack connects it to a copied instrument (#73)
				for (ObjectId& slotId : channel.slots)
				{
					Slot slot = project.slots.at(slotId);
					if (const auto live = states.find(slotId); live != states.end())
						live->second.store(slot.plugin, slot.state, slot.parameters);
					slot.id = project.newId();
					slot.channel = channel.id;
					// The copy's split output stays off: it was routed to the source track's destinations (#638).
					slot.splitLeft = 0;
					slot.splitRight = 0;
					// Its side-chain connections are lost, as when an effect is copied to another channel (#74).
					slot.clearSideChain();
					slots[slotId] = slot.id;
					slotId = slot.id;
					project.slots[slot.id] = std::move(slot);
				}
				channels[copy.channel] = channel.id;
				copy.channel = channel.id;
				project.channels[channel.id] = std::move(channel);
				// The quick controls' plugin targets go to the copied slots, as the lanes' do below.
				for (std::optional<AutomationTarget>& control : copy.quickControls)
					if (control.has_value() && control->type == AutomationTargetType::Plugin)
						if (const auto copied = slots.find(control->slot); copied != slots.end())
							control->slot = copied->second;
			}
			added.emplace_back("track.added", Json{{"track", nullptr}, {"channel", nullptr}});
			const size_t trackEvent = added.size() - 1;

			// Audio parts hold the copies of their events.
			std::map<ObjectId, ObjectId> audioParts;
			std::vector<AudioPart> copiedParts;
			for (const auto& [partId, part] : project.audioParts)
				if (part.track == id)
					copiedParts.push_back(part);
			for (AudioPart& part : copiedParts)
			{
				audioParts[part.id] = project.newId();
				part.id = audioParts.at(part.id);
				part.track = copy.id;
				ownGroup(part);
				project.audioParts[part.id] = part;
				added.emplace_back("audioPart.added", Json{{"part", toJson(part)}});
			}
			// Crossfades join the copies of the events they joined. The copies come in front, as added last, in the
			// order the events are stacked in (#99): their new ids follow it.
			std::map<ObjectId, ObjectId> events;
			std::vector<AudioEvent> audio;
			for (const auto& [eventId, event] : project.audioEvents)
				if (event.track == id)
					audio.push_back(event);
			std::vector<const AudioEvent*> stacked;
			stacked.reserve(audio.size());
			for (const AudioEvent& event : audio)
				stacked.push_back(&event);
			std::stable_sort(stacked.begin(), stacked.end(),
				[](const AudioEvent* a, const AudioEvent* b) { return stackKey(*a) < stackKey(*b); });
			for (const AudioEvent* event : stacked)
				events[event->id] = project.newId();
			for (AudioEvent& event : audio)
			{
				event.id = events.at(event.id);
				event.front = 0;
				event.track = copy.id;
				ownGroup(event);
				remapCopiedEvent(event, events);
				const auto part = audioParts.find(event.part);
				event.part = part == audioParts.end() ? 0 : part->second;
				project.audioEvents[event.id] = event;
				added.emplace_back("audioEvent.added", Json{{"event", toJson(event)}});
			}
			for (Pattern& pattern : copiedPatterns)
			{
				pattern.id = patterns.at(pattern.id);
				pattern.track = copy.id;
				added.emplace_back("pattern.added", Json{{"pattern", toJson(pattern)}});
				project.patterns[pattern.id] = std::move(pattern);
			}
			std::vector<MidiPart> parts;
			for (const auto& [partId, part] : project.midiParts)
				if (part.track == id)
					parts.push_back(part);
			for (MidiPart& part : parts)
			{
				part.id = project.newId();
				part.track = copy.id;
				ownGroup(part);
				if (const auto pattern = patterns.find(part.pattern); pattern != patterns.end())
					part.pattern = pattern->second;
				if (part.shared == 0) // a shared copy stays one, with the notes and controllers it shares
					renumber(project, part);
				added.emplace_back("midiPart.added", Json{{"part", toJson(part)}});
				project.midiParts[part.id] = std::move(part);
			}
			std::vector<Marker> markers;
			for (const auto& [markerId, marker] : project.markers)
				if (marker.track == id)
					markers.push_back(marker);
			for (Marker& marker : markers)
			{
				marker.id = project.newId();
				marker.track = copy.id;
				project.markers[marker.id] = marker;
				added.emplace_back("marker.added", Json{{"marker", toJson(marker)}});
			}
			std::vector<VideoEvent> videoEvents;
			for (const auto& [eventId, event] : project.videoEvents)
				if (event.track == id)
					videoEvents.push_back(event);
			for (VideoEvent& event : videoEvents)
			{
				event.id = project.newId();
				event.track = copy.id;
				project.videoEvents[event.id] = event;
				added.emplace_back("videoEvent.added", Json{{"event", toJson(event)}});
			}
			std::vector<AutomationLane> lanes;
			for (const auto& [laneId, lane] : project.automation)
				if (lane.track == id)
					lanes.push_back(lane);
			for (AutomationLane& lane : lanes)
			{
				lane.id = project.newId();
				lane.track = copy.id;
				if (lane.target.type == AutomationTargetType::Plugin)
					lane.target.slot = slots.at(lane.target.slot);
				std::map<ObjectId, AutomationPoint> points;
				for (const auto& [pointId, point] : lane.points)
				{
					AutomationPoint renumbered = point;
					renumbered.id = project.newId();
					points[renumbered.id] = renumbered;
				}
				lane.points = std::move(points);
				std::map<ObjectId, AutomationPoint> trim; // the trim curve kept apart (#122)
				for (const auto& [pointId, point] : lane.trim)
				{
					AutomationPoint renumbered = point;
					renumbered.id = project.newId();
					trim[renumbered.id] = renumbered;
				}
				lane.trim = std::move(trim);
				added.emplace_back("automationLane.added", Json{{"lane", toJson(lane)}});
				project.automation[lane.id] = std::move(lane);
			}

			const std::vector<ObjectId> children = project.trackById.at(id).children;
			for (const ObjectId child : children)
				copy.children.push_back(copyTrack(project, child, copy.id, channels, slots, groups, states, added));
			added[trackEvent].second["track"] = toJson(copy);
			const ObjectId copyId = copy.id;
			project.trackById[copyId] = std::move(copy);
			return copyId;
		}

		// The slot of the hosted plugin's parameter that a track's lane or modulator targets, a hosted instrument's its
		// channel's id, or 0 for another target.
		ObjectId targetSlot(const Project& project, ObjectId track, const AutomationTarget& target)
		{
			if (target.type == AutomationTargetType::Plugin)
				return target.slot;
			if (target.type == AutomationTargetType::Instrument)
				if (const Channel* played = instrumentChannelOf(project, project.trackById.at(track)))
					return played->id;
			return 0;
		}

		// The parameters that modulators move, by their slots (targetSlot).
		std::set<std::pair<ObjectId, uint32_t>> modulatedParameters(const Project& project)
		{
			std::set<std::pair<ObjectId, uint32_t>> moved;
			for (const Modulator& modulator : project.modulators)
				for (const ModulatorConnection& connection : modulator.connections)
					if (!modulator.bypass && !connection.bypass && connection.modulator == 0)
						moved.emplace(
							targetSlot(project, modulator.track, connection.target), connection.target.parameter);
			return moved;
		}

		// Those and the parameters with an automation lane that has points, only lanes that play if playing.
		std::set<std::pair<ObjectId, uint32_t>> movedParameters(const Project& project, bool playing)
		{
			std::set<std::pair<ObjectId, uint32_t>> moved = modulatedParameters(project);
			for (const auto& [id, lane] : project.automation)
				if (!lane.points.empty() && (!playing || readsAutomation(lane, project.automationSettings)))
					moved.emplace(targetSlot(project, lane.track, lane.target), lane.target.parameter);
			return moved;
		}

		// The slots of a track and the tracks inside it, a hosted instrument's by its channel's id.
		std::vector<ObjectId> slotsInside(const Project& project, ObjectId track)
		{
			std::vector<ObjectId> slots;
			if (project.trackById.count(track) == 0)
				return slots;
			for (const ObjectId id : subtree(project, track))
				if (const auto channel = project.channels.find(project.trackById.at(id).channel);
					channel != project.channels.end())
				{
					slots.push_back(channel->first);
					slots.insert(slots.end(), channel->second.slots.begin(), channel->second.slots.end());
				}
			return slots;
		}

		Json duplicateTrack(Project& project, CommandContext& context, const plugins::SlotInstances::LiveStates& states)
		{
			const ObjectId id = context.parameters().at("track").get<ObjectId>();
			const Track& track = find(project.trackById, id, "track");
			require(track.type != TrackType::Marker || countTracks(project, TrackType::Marker) < g_maxMarkerTracks,
				"a project has at most " + std::to_string(g_maxMarkerTracks) + " marker tracks");
			require(track.type != TrackType::Tempo, "a project has one tempo track at most");
			require(track.type != TrackType::Signature, "a project has one signature track at most");
			require(track.type != TrackType::Arranger, "a project has one arranger track at most");
			require(track.type != TrackType::Transpose, "a project has one transpose track at most");
			require(track.type != TrackType::Chord, "a project has one chord track at most");
			require(track.type != TrackType::Video || countTracks(project, TrackType::Video) < g_maxVideoTracks,
				"a project has at most " + std::to_string(g_maxVideoTracks) + " video tracks");
			const ObjectId parent = track.parent;
			std::map<ObjectId, ObjectId> channels;
			std::map<ObjectId, ObjectId> slots;
			std::map<ObjectId, ObjectId> groups;
			std::vector<std::pair<std::string, Json>> added;
			const ObjectId copy = copyTrack(project, id, parent, channels, slots, groups, states, added);
			std::map<ObjectId, ObjectId> targets = channels;
			targets.insert(slots.begin(), slots.end()); // routes to a copied plugin's side-chain input (#74)
			const std::vector<Bus> previous = project.busses;
			for (const Bus& bus : previous)
				if (const auto target = channels.find(bus.parent); target != channels.end())
				{
					Bus child = bus;
					child.id = project.newId();
					child.parent = target->second;
					child.stripSideChain.clear(); // as the channel's
					targets[bus.id] = child.id;
					project.busses.push_back(child);
					added.emplace_back("bus.added", Json{{"bus", toJson(child)}});
				}
			// Channels that played or sent to a copied channel play or send to its copy.
			for (const auto& [original, duplicate] : channels)
			{
				Channel& channel = project.channels.at(duplicate);
				if (const auto output = targets.find(channel.output); output != targets.end())
					channel.output = output->second;
				for (ObjectId& destination : channel.directRouting.destinations)
					if (const auto target = targets.find(destination); target != targets.end())
						destination = target->second;
				for (Send& send : channel.sends)
					if (const auto destination = targets.find(send.destination); destination != targets.end())
						send.destination = destination->second;
				for (midi::EffectSlot& slot : channel.midiSends.slots)
					if (const auto output = channels.find(slot.output); output != channels.end())
						slot.output = output->second;
				// And a copied return plays the output of the copied instrument (#73).
				const InstrumentOutput played = project.channels.at(original).instrumentOutput;
				if (const auto instrument = channels.find(played.channel); instrument != channels.end())
					channel.instrumentOutput = {instrument->second, played.output};
			}
			std::vector<ObjectId>& list = siblings(project, parent);
			list.insert(std::next(std::find(list.begin(), list.end(), id)), copy);
			// A layered instrument's folder with its source inside is a layered instrument again (#1854).
			const Project& copied = project;
			const auto trackCopy = [&copied, &channels](ObjectId original) -> ObjectId
			{
				const auto channel = channels.find(copied.trackById.at(original).channel);
				return channel == channels.end() ? 0 : copied.channels.at(channel->second).track;
			};
			const bool layered = copyLayered(copied, project, trackCopy);
			const bool modulated = copyModulators(copied, project, trackCopy,
				[&slots](ObjectId original) -> ObjectId
				{
					const auto slot = slots.find(original);
					return slot == slots.end() ? 0 : slot->second;
				});
			for (auto& [name, data] : added)
			{
				if (name == "track.added" && data.at("track").at("channel") != 0)
					data["channel"] = toJson(project.channels.at(data.at("track").at("channel").get<ObjectId>()));
				if (name == "chord.changed")
					data = chordJson(project);
				context.emit(name, data);
			}
			if (layered)
				context.emit("layered.changed", Json{{"layered", layeredJson(project)}});
			if (modulated)
				context.emit("modulators.changed", Json{{"modulators", modulatorsJson(project)}});
			return {{"track", toJson(project.trackById.at(copy))}};
		}

		Json moveTrack(Project& project, CommandContext& context)
		{
			const Json& parameters = context.parameters();
			moveInto(project, parameters.at("track").get<ObjectId>(), folderParent(project, parameters),
				parameters.at("index").get<int64_t>(), context);
			return Json::object();
		}

		Json removeTrack(Project& project, CommandContext& context)
		{
			const ObjectId id = context.parameters().at("track").get<ObjectId>();
			const Track& track = find(project.trackById, id, "track");
			std::vector<ObjectId>& list = siblings(project, track.parent);
			list.erase(std::find(list.begin(), list.end(), id));

			std::vector<ObjectId> channels;
			const std::vector<ObjectId> removedTracks = subtree(project, id);
			if (admTracksRemoved(project, removedTracks))
				context.emit("adm.changed", admStructureJson(project));
			for (const ObjectId removed : removedTracks)
			{
				const Track& gone = project.trackById.at(removed);
				if (gone.channel != 0)
					channels.push_back(gone.channel);
				for (auto event = project.audioEvents.begin(); event != project.audioEvents.end();)
					event = event->second.track == removed ? project.audioEvents.erase(event) : std::next(event);
				for (auto part = project.audioParts.begin(); part != project.audioParts.end();)
					part = part->second.track == removed ? project.audioParts.erase(part) : std::next(part);
				for (auto part = project.midiParts.begin(); part != project.midiParts.end();)
					part = part->second.track == removed ? project.midiParts.erase(part) : std::next(part);
				for (auto marker = project.markers.begin(); marker != project.markers.end();)
					marker = marker->second.track == removed ? project.markers.erase(marker) : std::next(marker);
				for (auto event = project.videoEvents.begin(); event != project.videoEvents.end();)
					event = event->second.track == removed ? project.videoEvents.erase(event) : std::next(event);
				for (auto lane = project.automation.begin(); lane != project.automation.end();)
					lane = lane->second.track == removed ? project.automation.erase(lane) : std::next(lane);
				if (gone.type == TrackType::Arranger)
				{
					project.arranger = Arranger();
					context.emit("arranger.changed", arrangerJson(project));
				}
				if (gone.type == TrackType::Transpose)
				{
					project.transpose = TransposeTrack();
					context.emit("transpose.changed", transposeJson(project));
				}
				if (gone.type == TrackType::Chord)
				{
					project.chords = ChordTrack();
					context.emit("chord.changed", chordJson(project));
				}
				// Its Follow Chord Track settings go with it, and so does its place as an audition track or master.
				ChordTrack& chords = project.chords;
				bool chordsChanged = chords.follow.erase(removed) != 0 || chords.audition == removed;
				if (chords.audition == removed)
					chords.audition = 0;
				for (auto& [follower, follow] : chords.follow)
					if (follow.master == removed)
					{
						follow.master = 0;
						chordsChanged = true;
					}
				if (chordsChanged)
					context.emit("chord.changed", chordJson(project));
				// A chord pads player that played it plays none now (reference manual p. 1377).
				bool padsChanged = false;
				for (ChordPlayer& player : project.chordPads.players)
					if (player.track == removed)
					{
						player.track = 0;
						padsChanged = true;
					}
				if (padsChanged)
					context.emit("chordPads.changed", chordPadsJson(project));
				if (layeredTrackRemoved(project, removed))
					context.emit("layered.changed", Json{{"layered", layeredJson(project)}});
				if (modulatorTrackRemoved(project, removed))
					context.emit("modulators.changed", Json{{"modulators", modulatorsJson(project)}});
				if (gone.channel != 0)
					for (const ObjectId slot : project.channels.at(gone.channel).slots)
					{
						project.slots.erase(slot);
						channels.push_back(slot); // what is routed to its side-chain input (#74)
					}
				project.channels.erase(gone.channel);
				project.trackById.erase(removed);
				context.emit("track.removed", {{"track", removed}});
			}
			disconnect(project, channels, context);
			// Without the active marker track, the topmost marker track is the active one.
			if (project.activeMarkerTrack == id)
			{
				const auto top = std::find_if(project.tracks.begin(), project.tracks.end(),
					[&project](ObjectId track) { return project.trackById.at(track).type == TrackType::Marker; });
				activateMarkerTrack(project, top == project.tracks.end() ? 0 : *top, context);
			}
			return Json::object();
		}

		// The tracks track.removeEmpty removes (docs/features/track-list.md): audio, instrument, MIDI, video and marker
		// tracks without events, parts, markers, automation or other versions, and folders without tracks, unless a
		// channel of another track plays or sends into theirs. Plugins in a channel's slots and an instrument track's
		// instrument don't keep a track. Group and effect tracks are where others play through, VCA tracks control
		// channels, ruler, tempo and signature tracks hold no events. What goes can leave others empty, such as a
		// folder that held only empty tracks or an instrument track that only empty MIDI tracks played, so it looks
		// again until nothing more goes. What a track holds is the same in the track list's warning before Remove
		// Selected Tracks (TrackList::build, src/ui/tracklist.cpp): change both together.
		std::set<ObjectId> emptyTracks(const Project& project)
		{
			std::set<ObjectId> holding;
			const auto hold = [&holding](const auto& objects)
			{
				for (const auto& item : objects)
					holding.insert(item.second.track);
			};
			hold(project.audioEvents);
			hold(project.audioParts);
			hold(project.midiParts);
			hold(project.markers);
			hold(project.videoEvents);
			hold(project.automation);
			holding.merge(layeredTracks(project)); // a layered instrument's tracks, whose layers have no parts
			for (const auto& [id, track] : project.trackById)
				if (track.versions.size() > 1) // its other versions hold events or parts, or will
					holding.insert(id);
			std::set<ObjectId> gone;
			size_t before = 0;
			do
			{
				before = gone.size();
				std::set<ObjectId> filled; // folders with tracks that stay
				std::set<ObjectId> played; // channels that tracks that stay play or send into
				for (const auto& [id, track] : project.trackById)
				{
					if (gone.count(id) != 0)
						continue;
					filled.insert(track.parent);
					if (track.channel == 0)
						continue;
					const Channel& channel = project.channels.at(track.channel);
					played.insert(routedObject(project, channel.output));
					for (const ObjectId destination : channel.directRouting.destinations)
						played.insert(routedObject(project, destination));
					for (const Send& send : channel.sends)
						played.insert(routedObject(project, send.destination));
				}
				for (const auto& [id, track] : project.trackById)
				{
					const bool kind = track.type == TrackType::Audio || track.type == TrackType::Instrument ||
						track.type == TrackType::Midi || track.type == TrackType::Marker ||
						track.type == TrackType::Video || track.type == TrackType::Folder;
					if (kind && holding.count(id) == 0 && filled.count(id) == 0 &&
						(track.channel == 0 || played.count(track.channel) == 0))
						gone.insert(id);
				}
			} while (gone.size() != before);
			return gone;
		}

		Json removeEmptyTracks(Project& project, CommandContext& context)
		{
			const ObjectId activeBefore = project.activeMarkerTrack;
			const std::set<ObjectId> gone = emptyTracks(project);
			Json removed = Json::array();
			std::vector<ObjectId> top; // a folder takes the tracks inside it along
			for (const ObjectId id : project.trackOrder())
				if (gone.count(id) != 0)
				{
					removed.push_back(id);
					if (gone.count(project.trackById.at(id).parent) == 0)
						top.push_back(id);
				}
			for (const ObjectId id : top)
			{
				const Json parameters = {{"track", id}}; // the context keeps a reference
				CommandContext inner(parameters, &context);
				removeTrack(project, inner);
			}
			announceFinalMarkerTrack(project, activeBefore, context);
			return Json{{"tracks", std::move(removed)}};
		}

		// channel.set's sends: each changes what it has of the send with its number.
		void setSends(const Project& project, Channel& changed, const Json& sends)
		{
			require(changed.format != ChannelFormat::None, "a MIDI channel has no sends");
			for (const Json& item : sends)
			{
				const auto number = item.at("send").get<int64_t>();
				requireRange(number, 1, static_cast<int64_t>(g_maxSends), "send");
				Send& send = changed.sends[static_cast<size_t>(number - 1)];
				if (item.contains("destination"))
				{
					send.destination = item.at("destination").get<ObjectId>();
					send.sideChainInput = routeSideChainInput(project, send.destination, 0, item);
					require(send.destination == 0 || isRouteDestination(project, send.destination, send.sideChainInput),
						"a send's destination must be a group or effect channel, or a plugin's side-chain input");
					require(send.destination == 0 || !routingLoops(project, changed.id, send.destination),
						"sending channel " + idText(changed.id) + " to " + idText(send.destination) +
							" would make a loop");
				}
				send.sideChainInput = routeSideChainInput(project, send.destination, send.sideChainInput, item);
				send.on = item.value("on", send.on);
				// Like the fader, the level stops at its ends.
				if (item.contains("level"))
					send.level = std::clamp(item.at("level").get<double>(), g_minChannelVolume, project.maxVolume);
				send.preFader = item.value("preFader", send.preFader);
				const bool panEdit = item.contains("pan") || item.contains("panLeft") || item.contains("panRight") ||
					item.contains("panner") || item.contains("surround") || item.contains("speakerStates");
				require(!item.value("linkPan", send.linkPan) || !panEdit,
					"a linked send panner cannot be edited; unlink it first");
				Json settings = toJson(send);
				settings.update(item);
				readSendPanning(send, settings);
			}
		}

		// channel.set's cue sends: each changes what it has of the send to the cue mix with its number.
		void setCueSends(const Project& project, Channel& changed, const Json& cueSends)
		{
			require(changed.format != ChannelFormat::None, "a MIDI channel has no cue sends");
			for (const Json& item : cueSends)
			{
				const auto slot = item.at("cue").get<int64_t>();
				requireRange(slot, 1, static_cast<int64_t>(g_maxCueMixes), "cue");
				require(std::any_of(project.cueMixes.begin(), project.cueMixes.end(),
							[slot](const CueMix& cue) { return cue.slot == slot; }),
					"no cue mix in slot " + std::to_string(slot));
				CueSend& send = changed.cueSends[static_cast<size_t>(slot - 1)];
				send.on = item.value("on", send.on);
				if (item.contains("level"))
					send.level = std::clamp(item.at("level").get<double>(), g_minChannelVolume, project.maxVolume);
				if (item.contains("pan"))
				{
					send.pan = item.at("pan").get<double>();
					require(send.pan >= -1.0 && send.pan <= 1.0, "pan must be from -1 to 1");
				}
				send.preFader = item.value("preFader", send.preFader);
				try
				{
					if (item.contains("surround"))
						readPannerSurround(item.at("surround"), send.surround, "cue send surround");
					if (item.contains("speakerStates"))
						readSpeakerStates(item.at("speakerStates"), send.speakers, "cue send speakerStates");
					if (item.contains("converter"))
						send.converter =
							formatConverterFromJson(item.at("converter"), send.converter, "cue send converter");
				}
				catch (const std::invalid_argument& error)
				{
					throw CommandError(error.what());
				}
			}
		}

		// channel.set's directRouting: summing and the routes, each if given its slot (1 to 8), destination and active.
		// Slot 1's destination mirrors the channel's output.
		void setDirectRouting(const Project& project, Channel& changed, const Json& routing)
		{
			require(changed.format != ChannelFormat::None, "a MIDI or VCA channel has no direct routing");
			require(routing.is_object(), "directRouting must be an object");
			const Json empty = Json::array();
			const Json& routes = routing.contains("routes") ? routing.at("routes") : empty;
			require(routes.is_array(), "directRouting routes must be an array");
			if (routing.contains("summing"))
				changed.directRouting.summing = routing.at("summing").get<bool>();
			const auto destination = [&changed](size_t slot) -> ObjectId
			{ return slot == 0 ? changed.output : changed.directRouting.destinations[slot - 1]; };
			const auto checkActive = [&changed, &destination](size_t slot)
			{
				if (((changed.directRouting.actives >> slot) & 1) != 0 && destination(slot) == 0)
					changed.directRouting.actives &= static_cast<uint8_t>(~(1u << slot));
			};
			for (const Json& item : routes)
			{
				require(item.is_object(), "a direct routing route must be an object");
				const auto number = item.at("slot").get<int64_t>();
				requireRange(number, 1, static_cast<int64_t>(g_maxDirectRoutes), "direct routing slot");
				const auto slot = static_cast<size_t>(number - 1);
				uint32_t& input = changed.directRouting.sideChainInputs[slot];
				if (!item.contains("destination"))
				{
					input = routeSideChainInput(project, destination(slot), input, item);
					continue;
				}
				const ObjectId target = item.at("destination").get<ObjectId>();
				if (slot == 0)
				{
					changed.output = target;
					input = routeSideChainInput(project, target, input, item);
					checkOutput(project, changed, target, &changed, input);
					if (target != 0)
						changed.midiPort.clear();
				}
				else
				{
					input = routeSideChainInput(project, target, input, item);
					require(target == 0 || isOutputDestination(project, target, input),
						"a direct routing destination must be an output bus, a group or an effect channel, or a "
						"plugin's side-chain input");
					changed.directRouting.destinations[slot - 1] = target;
				}
				if (target == 0)
					changed.directRouting.actives &= static_cast<uint8_t>(~(1u << slot));
				checkActive(slot);
			}
			for (const Json& item : routes)
			{
				if (!item.contains("active"))
					continue;
				const auto number = item.at("slot").get<int64_t>();
				requireRange(number, 1, static_cast<int64_t>(g_maxDirectRoutes), "direct routing slot");
				const auto slot = static_cast<size_t>(number - 1);
				if (item.at("active").get<bool>())
				{
					require(destination(slot) != 0, "a direct routing slot needs a destination to be active");
					if (!changed.directRouting.summing)
						changed.directRouting.actives = 0;
					changed.directRouting.actives |= static_cast<uint8_t>(1u << slot);
				}
				else
				{
					changed.directRouting.actives &= static_cast<uint8_t>(~(1u << slot));
				}
				checkActive(slot);
			}
			normalizeDirectRouting(changed.directRouting);
			for (size_t slot = 0; slot < g_maxDirectRoutes; ++slot)
			{
				const ObjectId target = destination(slot);
				require(target == 0 || !routingLoops(project, changed.id, target, &changed),
					"direct routing channel " + idText(changed.id) + " to " + idText(target) + " would make a loop");
			}
		}

		// A linked channel's sections: the pre section's, the equalizer's or the strip's changes go on by as much as
		// they moved on the channel (p. 460, without Abs), stopping at the parameters' ends; a switch, or with absolute
		// every value, goes on as it is now.
		void moveSectionOn(const ChannelSections& before, const ChannelSections& after, ChannelSections& to,
			const std::string& section, bool absolute)
		{
			for (const processors::ParameterInfo& info : stripParameters())
			{
				if (section != stripKey(info.id))
					continue;
				const double moved = stripValue(after, info.id) - stripValue(before, info.id);
				if (moved == 0.0)
					continue;
				if (info.stepped || absolute)
					setStripValue(to, info.id, stripValue(after, info.id));
				else
					// By as much as it moved, stopping at the parameter's ends.
					setStripValue(to, info.id, std::clamp(stripValue(to, info.id) + moved, info.minimum, info.maximum));
			}
			if (section != "strip")
				return;
			if (after.stripOrder != before.stripOrder)
				to.stripOrder = after.stripOrder;
			if (after.stripPreInserts != before.stripPreInserts)
				to.stripPreInserts = after.stripPreInserts;
		}

		// The format converter's levels in dB, as its JSON names them, with the ends a linked channel stops at (the
		// schema's range, p. 834).
		constexpr double g_minConverterLevel = -144.0;
		constexpr double g_maxConverterLevel = 12.0;
		constexpr std::pair<const char*, double FormatConverter::*> g_converterLevels[] = {
			{"centerLevel", &FormatConverter::centerLevel}, {"lfeLevel", &FormatConverter::lfeLevel},
			{"surroundLevel", &FormatConverter::surroundLevel}, {"sideLevel", &FormatConverter::sideLevel},
			{"topLevel", &FormatConverter::topLevel}, {"gain", &FormatConverter::globalGain}};

		// A linked channel's format converter (#188, pp. 831-834): its levels by as much as the channel's moved,
		// stopping at their ends, or with absolute as the channel's are now; its switches as they are now, and the
		// solo and mute states of the speaker names the change gives, as the panner's speaker states go.
		void moveConverterOn(const FormatConverter& before, const FormatConverter& after, FormatConverter& to,
			const Json& given, bool absolute)
		{
			if (!given.is_object())
				return; // the channel's own read refused it
			const Json was = formatConverterToJson(before);
			const Json now = formatConverterToJson(after);
			Json settings = Json::object();
			for (const auto& [key, value] : given.items())
			{
				if (!now.contains(key))
					continue;
				double FormatConverter::* level = nullptr;
				for (const auto& [name, member] : g_converterLevels)
					if (key == name)
						level = member;
				if (level != nullptr)
				{
					const double moved = now.at(key).get<double>() - was.at(key).get<double>();
					settings[key] = absolute ? now.at(key).get<double>()
											 : std::clamp(to.*level + moved, g_minConverterLevel, g_maxConverterLevel);
					continue;
				}
				if (key == "inputs" || key == "outputs")
				{
					Json states = Json::object();
					if (value.is_object())
						for (const auto& [kind, names] : value.items())
						{
							Json kept = Json::array();
							if (names.is_array() && now.at(key).contains(kind))
								for (const Json& name : names)
									if (std::find(now.at(key).at(kind).begin(), now.at(key).at(kind).end(), name) !=
										now.at(key).at(kind).end())
										kept.push_back(name);
							states[kind] = std::move(kept);
						}
					settings[key] = std::move(states);
					continue;
				}
				settings[key] = now.at(key); // a switch or a solo button, as the channel has it now
			}
			to = formatConverterFromJson(settings, to, "converter");
		}

		// A linked channel's sends: the same changes as the channel's, its levels by as much as the channel's moved,
		// stopping at their ends, or with absolute as the channel's are now.
		void setLinkedSends(const Project& project, const Channel& before, const Channel& after, const Json& sends,
			Channel& to, bool absolute)
		{
			require(to.format != ChannelFormat::None, "a MIDI channel has no sends");
			for (const Json& item : sends)
			{
				const auto number = item.at("send").get<int64_t>();
				requireRange(number, 1, static_cast<int64_t>(g_maxSends), "send");
				Send& send = to.sends[static_cast<size_t>(number - 1)];
				if (item.contains("destination"))
				{
					send.destination = item.at("destination").get<ObjectId>();
					send.sideChainInput = routeSideChainInput(project, send.destination, 0, item);
					require(send.destination == 0 || isRouteDestination(project, send.destination, send.sideChainInput),
						"a send's destination must be a group or effect channel, or a plugin's side-chain input");
					require(send.destination == 0 || !routingLoops(project, to.id, send.destination),
						"sending channel " + idText(to.id) + " to " + idText(send.destination) + " would make a loop");
				}
				send.sideChainInput = routeSideChainInput(project, send.destination, send.sideChainInput, item);
				send.on = item.value("on", send.on);
				if (item.contains("level"))
				{
					const auto index = static_cast<size_t>(number - 1);
					const double moved = linkedLevelMove(before.sends[index].level, after.sends[index].level);
					// Like the fader, the level stops at its ends.
					send.level = absolute ? after.sends[index].level
										  : std::clamp(send.level + moved, g_minChannelVolume, project.maxVolume);
				}
				send.preFader = item.value("preFader", send.preFader);
				// The send panner (pp. 556-557): pan, panLeft and panRight by as much as they moved on the channel's
				// send, stopping at -1 and 1, or with absolute as they are now (p. 460); panner and linkPan as given. A
				// send that follows its channel's pan (as the command leaves it) takes no pan edit, as it takes none
				// from the user.
				const auto index = static_cast<size_t>(number - 1);
				const bool followsPan = item.value("linkPan", send.linkPan);
				Json settings = toJson(send);
				for (const auto& [key, member] : {std::pair{"pan", &Send::pan}, std::pair{"panLeft", &Send::panLeft},
						 std::pair{"panRight", &Send::panRight}})
					if (item.contains(key) && !followsPan)
						settings[key] = absolute
							? after.sends[index].*member
							: std::clamp(
								  send.*member + after.sends[index].*member - before.sends[index].*member, -1.0, 1.0);
				if (item.contains("panner") && !followsPan)
					settings["panner"] = item.at("panner");
				if (item.contains("linkPan"))
					settings["linkPan"] = item.at("linkPan");
				if (item.contains("surround") && !followsPan)
					settings["surround"] =
						absolute ? pannerSurroundToJson(after.sends[index].surround) : item.at("surround");
				if (item.contains("speakerStates") && !followsPan)
					settings["speakerStates"] = item.at("speakerStates");
				readSendPanning(send, settings);
				if (absolute && item.contains("speakerStates") && !followsPan)
					send.speakers = after.sends[index].speakers;
			}
		}

		// Passes channel.set's fader, pan and buttons on to the channels linked to the channel: the fader and the pan
		// by as much as they moved, stopping at their ends, the buttons as they are now; its eq, strip and sends by as
		// much as they moved, the switches as they are now; and its input and output routing as given, to each channel
		// that can take them. With absolute (Abs, p. 460) every value goes on as it is now. The channels of quickLink
		// (Q-Link, p. 461) take every change as if a group linked them all, with the channels linked to them, and also
		// the pre section, the combined panner, the MIDI pan and the cue sends, which no group links. Returns the
		// channels the solo went on to.
		std::set<ObjectId> passOn(
			Project& project, const Channel& before, ObjectId id, const Json& parameters, CommandContext& context)
		{
			const Channel& channel = project.channels.at(id);
			const bool linked = parameters.value("linked", true);
			const bool absolute = parameters.value("absolute", false);
			std::vector<ObjectId> quick;
			for (const ObjectId other : parameters.value("quickLink", std::vector<ObjectId>{}))
				if (other != id && std::find(quick.begin(), quick.end(), other) == quick.end())
					quick.push_back(other);
			const auto targets = [&](const std::string& key) { return linkedTo(project, id, key, linked, quick); };
			std::map<ObjectId, Channel> changed;
			const auto follower = [&](ObjectId other) -> Channel&
			{
				const auto found = changed.find(other);
				return found != changed.end() ? found->second : changed[other] = project.channels.at(other);
			};
			const auto typeOf = [&project](const Channel& other) { return project.trackById.at(other.track).type; };
			std::set<ObjectId> soloed;
			for (const auto& [key, member] : {std::pair{"volume", &Channel::volume}, std::pair{"pan", &Channel::pan}})
			{
				if (parameters.contains(key) && channel.*member != before.*member)
					for (const ObjectId other : targets(key))
					{
						Channel& to = follower(other);
						double moved = channel.*member - (absolute ? to : before).*member;
						if (!absolute && member == &Channel::volume)
							moved = linkedLevelMove(before.volume, channel.volume);
						followLinkedMove(project, to, key, moved);
					}
			}
			// The combined panner's sides, by as much as they moved, and its bypass as it is now: Q-Link only.
			for (const auto& [key, member] :
				{std::pair{"panLeft", &Channel::panLeft}, std::pair{"panRight", &Channel::panRight}})
			{
				const double moved = channel.*member - before.*member;
				if (parameters.contains(key) && moved != 0.0)
					for (const ObjectId other : quick)
						if (Channel& to = follower(other); to.format != ChannelFormat::None)
							to.*member = absolute ? channel.*member : std::clamp(to.*member + moved, -1.0, 1.0);
			}
			if (parameters.contains("panBypass"))
				for (const ObjectId other : quick)
					if (Channel& to = follower(other); to.format != ChannelFormat::None)
						to.panBypass = channel.panBypass;
			// Cue Sends Bypass (p. 512) as it is now, like the pan bypass: Q-Link only.
			if (parameters.contains("cueSendsBypass"))
				for (const ObjectId other : quick)
					if (Channel& to = follower(other); to.format != ChannelFormat::None)
						to.cueSendsBypass = channel.cueSendsBypass;
			// A MIDI channel's pan: by as much as it moved while both have one, else as it is now.
			if (parameters.contains("midiPan") && channel.midiPan != before.midiPan)
				for (const ObjectId other : quick)
				{
					Channel& to = follower(other);
					if (typeOf(to) != TrackType::Midi)
						continue;
					if (absolute || !channel.midiPan || !before.midiPan || !to.midiPan)
						to.midiPan = channel.midiPan;
					else
						to.midiPan = std::clamp(*to.midiPan + *channel.midiPan - *before.midiPan, 0, 127);
				}
			for (const char* key : {"pre", "eq", "strip", "surround", "speakerStates", "sends"})
			{
				if (!parameters.contains(key))
					continue;
				const std::string name(key);
				const bool pre = name == "pre";
				// The surround panner and its speakers link with the pan.
				const std::string linkTarget = name == "surround" || name == "speakerStates" ? "pan" : name;
				for (const ObjectId other : pre ? quick : targets(linkTarget))
				{
					// A MIDI or VCA channel has no equalizers, dynamics or sends: its unused ones stay as they are.
					if (project.channels.at(other).format == ChannelFormat::None)
						continue;
					Channel& to = follower(other);
					Channel trial = to;
					try
					{
						if (name == "sends")
							setLinkedSends(project, before, channel, parameters.at(key), trial, absolute);
						else if (name == "speakerStates")
							trial.sections.speakers = absolute
								? channel.sections.speakers
								: sectionsFromJson(Json{{"speakerStates", parameters.at(key)}}, trial.sections)
									  .speakers;
						else
							moveSectionOn(before.sections, channel.sections, trial.sections, key, absolute);
					}
					catch (const std::exception&)
					{
						continue; // a send to itself or into a loop: it keeps its own
					}
					to = trial;
				}
			}
			// The format converter stands in for the panner, so its settings link with the pan, as the panner's do
			// (p. 831); the Channel Panner submenu's choice is part of the pan too and goes as it is now.
			if (parameters.contains("converter"))
				for (const ObjectId other : targets("pan"))
				{
					if (project.channels.at(other).format == ChannelFormat::None)
						continue;
					Channel& to = follower(other);
					moveConverterOn(before.sections.converter, channel.sections.converter, to.sections.converter,
						parameters.at("converter"), absolute);
				}
			if (parameters.contains("channelPanner") && channel.channelPanner != before.channelPanner)
				for (const ObjectId other : targets("pan"))
					if (project.channels.at(other).format != ChannelFormat::None)
						follower(other).channelPanner = channel.channelPanner;
			// The cue sends, which no group links: Q-Link only. Levels and pans by as much as they moved, the switches
			// as they are now.
			for (const Json& item : parameters.value("cueSends", Json::array()))
				for (const ObjectId other : quick)
				{
					Channel& to = follower(other);
					if (to.format == ChannelFormat::None)
						continue;
					const size_t slot = item.at("cue").get<size_t>() - 1;
					const CueSend& now = channel.cueSends[slot];
					const CueSend& then = before.cueSends[slot];
					CueSend& send = to.cueSends[slot];
					if (item.contains("on"))
						send.on = now.on;
					if (item.contains("preFader"))
						send.preFader = now.preFader;
					if (item.contains("level"))
						send.level = absolute ? now.level
											  : std::clamp(send.level + linkedLevelMove(then.level, now.level),
													g_minChannelVolume, project.maxVolume);
					if (item.contains("pan"))
						send.pan = absolute ? now.pan : std::clamp(send.pan + now.pan - then.pan, -1.0, 1.0);
					if (item.contains("surround"))
					{
						Json settings = pannerSurroundToJson(send.surround);
						const Json& given = item.at("surround");
						if (!given.is_object())
							throw CommandError("cue send surround must be an object");
						for (const auto& [key, value] : given.items())
							settings[key] = value;
						readPannerSurround(settings, send.surround, "cue send surround");
					}
					if (item.contains("speakerStates"))
						readSpeakerStates(item.at("speakerStates"), send.speakers, "cue send speakerStates");
					// The converter stands in for the panner, so it goes with the pan, as the panner's settings do.
					if (item.contains("converter"))
						send.converter = now.converter;
				}
			// The routing (p. 458): the input and output go on as they are given, to each channel that can take them.
			for (const char* key : {"input", "output"})
			{
				const char* detail = key == std::string("input") ? "inputChannel" : "outputSideChainInput";
				if (!parameters.contains(key) && !parameters.contains(detail))
					continue;
				for (const ObjectId other : targets("routing"))
				{
					Channel& to = follower(other);
					if (typeOf(to) == TrackType::Vca)
						continue; // a VCA channel has no input or output
					Channel trial = to;
					try
					{
						if (std::string(key) == "input")
						{
							if (typeOf(to) != TrackType::Audio)
								continue; // only audio tracks have an input
							if (parameters.contains("input"))
							{
								trial.input = parameters.at("input").get<ObjectId>();
								trial.inputChannel.reset();
							}
							if (const auto single = parameters.find("inputChannel"); single != parameters.end())
								trial.inputChannel =
									single->is_null() ? std::nullopt : std::optional(single->get<int>());
							// A channel that can't take one of the bus's channels takes the bus.
							trial.inputChannel = singleInputChannel(project, trial);
							// As channel.set: an audio track records what an input bus brings in, and what an
							// output bus, a group or an effect channel plays (reference manual pp. 472-473).
							require(trial.input == 0 || isInputSource(project, trial.input),
								"input must be an input bus, an output bus, a group or an effect channel");
							// And channel.set's loop check, with the channel as this would leave it: one that would
							// record what comes back to it keeps its own input.
							require(trial.input == 0 || !routingLoops(project, trial.input, other, &trial),
								"recording channel " + idText(trial.input) + " into " + idText(other) +
									" would make a loop");
						}
						else
						{
							trial.output = parameters.value("output", trial.output);
							setOutputSideChainInput(project, trial, parameters);
							checkOutput(project, trial, trial.output, &trial, trial.directRouting.sideChainInputs[0]);
							if (const std::optional<DirectRoutingRepeat> repeat = directRoutingRepeat(trial))
								throw CommandError(directRoutingRepeatText(other, *repeat));
							if (trial.output != 0)
								trial.midiPort.clear();
						}
					}
					catch (const std::exception&)
					{
						continue; // a routing that would make a loop, or a MIDI channel's output that isn't an
								  // instrument's: it keeps its own
					}
					to = trial;
				}
			}
			// The direct routing (pp. 458, 492-494) goes on as given, to each audio channel that can take it: Summing
			// Mode, destinations and activations; a channel without a slot's destination can't switch to it and a
			// destination that would loop or repeat another slot's keeps the channel's own.
			if (parameters.contains("directRouting"))
				for (const ObjectId other : targets("routing"))
				{
					Channel& to = follower(other);
					if (to.format == ChannelFormat::None)
						continue; // a MIDI or VCA channel has no direct routing
					Channel trial = to;
					try
					{
						setDirectRouting(project, trial, parameters.at("directRouting"));
						if (const std::optional<DirectRoutingRepeat> repeat = directRoutingRepeat(trial))
							throw CommandError(directRoutingRepeatText(other, *repeat));
					}
					catch (const std::exception&)
					{
						continue;
					}
					to = trial;
				}
			const std::pair<const char*, bool Channel::*> buttons[] = {{"mute", &Channel::mute},
				{"solo", &Channel::solo}, {"soloDefeat", &Channel::soloDefeat}, {"listen", &Channel::listen},
				{"monitor", &Channel::monitor}, {"recordEnable", &Channel::recordEnable},
				{"latencyCompensation", &Channel::latencyCompensation}};
			for (const auto& [key, member] : buttons)
			{
				if (!parameters.contains(key))
					continue;
				const std::string name = key;
				for (const ObjectId other : targets(name))
				{
					Channel& to = follower(other);
					const TrackType type = typeOf(to);
					if (name == "listen" && to.format == ChannelFormat::None && type != TrackType::Vca)
						continue;
					if ((name == "monitor" || name == "recordEnable") && type != TrackType::Audio &&
						type != TrackType::Midi && type != TrackType::Instrument && type != TrackType::Vca)
						continue;
					if (name == "latencyCompensation" && type != TrackType::Midi && type != TrackType::Instrument)
						continue;
					// The buttons a freeze locks stay off (track.freeze).
					if ((name == "monitor" || name == "recordEnable") && channel.*member && lockedByFreeze(project, to))
						continue;
					to.*member = channel.*member;
					if (name == "solo")
						soloed.insert(other);
				}
			}
			for (auto& [other, to] : changed)
			{
				Channel& current = project.channels.at(other);
				if (current == to)
					continue;
				current = to;
				context.emit("channel.changed", {{"channel", toJson(current)}});
			}
			return soloed;
		}

		// Puts the values that channel.set's from gives into the channel as it was, for passOn to count from.
		void countFrom(Channel& before, const Json& from)
		{
			for (const auto& [key, member] : {std::pair{"volume", &Channel::volume}, std::pair{"pan", &Channel::pan},
					 std::pair{"panLeft", &Channel::panLeft}, std::pair{"panRight", &Channel::panRight}})
				before.*member = from.value(key, before.*member);
			if (from.contains("midiPan"))
				before.midiPan = from.at("midiPan").get<int>();
			for (const Json& send : from.value("sends", Json::array()))
			{
				const auto number = send.at("send").get<int64_t>();
				requireRange(number, 1, static_cast<int64_t>(g_maxSends), "send");
				double& level = before.sends[static_cast<size_t>(number - 1)].level;
				level = send.value("level", level);
			}
			try
			{
				before.sections = sectionsFromJson(from, before.sections);
			}
			catch (const std::invalid_argument& error)
			{
				throw CommandError(error.what());
			}
		}

		Json setChannel(Project& project, CommandContext& context)
		{
			const Json& parameters = context.parameters();
			Channel& channel = find(project.channels, parameters.at("channel").get<ObjectId>(), "channel");
			for (const ObjectId other : parameters.value("quickLink", std::vector<ObjectId>{}))
				require(project.channels.count(other) != 0, "no channel " + idText(other) + " in the project");
			const TrackType type = project.trackById.at(channel.track).type;
			Channel changed = channel;
			if (parameters.contains("channels") || parameters.contains("format"))
			{
				require(type != TrackType::Midi, "a MIDI channel has no audio channels");
				require(type != TrackType::Vca, "a VCA channel has no audio channels");
				changed.format = channelFormat(parameters, channel.format);
				if (changed.format != channel.format)
				{
					for (const Bus& bus : project.busses)
						if (bus.parent == channel.id)
						{
							const int channels = channelCount(changed.format);
							require(channelCount(bus.format) < channels &&
									std::all_of(bus.parentChannels.begin(), bus.parentChannels.end(),
										[channels](int index) { return index >= 0 && index < channels; }),
								"format would invalidate child bus " + idText(bus.id));
						}
					// A slot's split output is routed to a mono channel (#638), which this one must stay.
					require(!isSplitDestination(project, channel.id) || changed.format == ChannelFormat::Mono,
						"format would invalidate the split output routed to channel " + idText(channel.id));
					changed.inputChannel = singleInputChannel(project, changed); // only a mono track's
				}
			}
			require(type != TrackType::Vca ||
					(!parameters.contains("input") && !parameters.contains("output") &&
						!parameters.contains("instrument")),
				"a VCA channel has no input, output or instrument");
			route(project, channel, changed, parameters);
			for (const char* key : {"volume", "pan", "panner", "channelPanner", "panLeft", "panRight", "panBypass"})
				if (parameters.contains(key))
				{
					require(type != TrackType::Vca || std::string(key) == "volume", "a VCA channel has no pan");
					require(changed.format != ChannelFormat::None || type == TrackType::Vca,
						"a MIDI channel has no volume or pan");
				}
			// The fader stops at its ends.
			if (parameters.contains("volume"))
				changed.volume =
					std::clamp(parameters.at("volume").get<double>(), g_minChannelVolume, project.maxVolume);
			for (const auto& [key, value] : {std::pair{"pan", &changed.pan}, std::pair{"panLeft", &changed.panLeft},
					 std::pair{"panRight", &changed.panRight}})
			{
				*value = parameters.value(key, *value);
				require(*value >= -1.0 && *value <= 1.0, std::string(key) + " must be from -1 to 1");
			}
			if (parameters.contains("panner"))
				changed.panner = parameters.at("panner") == "combined" ? StereoPanner::Combined : StereoPanner::Balance;
			require(changed.panner == StereoPanner::Balance || changed.format == ChannelFormat::Stereo,
				"the combined panner is for stereo channels");
			changed.panBypass = parameters.value("panBypass", changed.panBypass);
			// The Channel Panner submenu (reference manual pp. 831-833): the panner the routing gives, or the format
			// converter where that is the alternative. A choice that doesn't apply to the channel's destination stays
			// for the next one that it does.
			if (parameters.contains("channelPanner"))
			{
				require(changed.format != ChannelFormat::None, "a MIDI channel has no channel panner");
				const std::optional<ChannelPanner> choice = parameters.at("channelPanner").is_string()
					? channelPannerFromName(parameters.at("channelPanner").get<std::string>())
					: std::nullopt;
				require(choice.has_value(), R"(channelPanner must be "panner" or "converter")");
				changed.channelPanner = *choice;
			}
			for (const auto& [key, value] :
				{std::pair{"midiVolume", &changed.midiVolume}, std::pair{"midiPan", &changed.midiPan}})
			{
				if (!parameters.contains(key))
					continue;
				require(type == TrackType::Midi, std::string("only MIDI channels have ") + key);
				const Json& given = parameters.at(key);
				if (given.is_null())
				{
					value->reset();
					continue;
				}
				const auto number = given.get<int64_t>();
				requireRange(number, 0, 127, key);
				*value = static_cast<int>(number);
			}
			for (const auto& [key, value, maximum] : {std::tuple{"program", &changed.program, int64_t{127}},
					 std::tuple{"bank", &changed.bank, int64_t{g_maxBank}},
					 std::tuple{"midiChannel", &changed.midiChannel, int64_t{15}}})
			{
				if (!parameters.contains(key))
					continue;
				if (std::string_view(key) == "midiChannel")
					require(type == TrackType::Midi, "only MIDI channels have midiChannel");
				else
					require(type == TrackType::Midi || externalInstrumentName(changed.instrument).has_value(),
						std::string("only MIDI channels and those that play an external instrument have ") + key);
				const Json& given = parameters.at(key);
				if (given.is_null())
				{
					value->reset();
					continue;
				}
				const auto number = given.get<int64_t>();
				requireRange(number, 0, maximum, key);
				*value = static_cast<int>(number);
			}
			if (parameters.contains("device"))
			{
				require(type == TrackType::Midi, "only MIDI channels have device");
				changed.device = parameters.at("device").get<std::string>();
			}
			for (const auto& [key, value] :
				{std::pair{"monitor", &changed.monitor}, std::pair{"recordEnable", &changed.recordEnable}})
			{
				if (!parameters.contains(key))
					continue;
				require(type == TrackType::Audio || type == TrackType::Midi || type == TrackType::Instrument ||
						type == TrackType::Vca,
					std::string("only audio, MIDI and instrument tracks and VCA faders have ") + key);
				*value = parameters.at(key).get<bool>();
			}
			// Nor does it play into a frozen instrument track with them on.
			require(!(changed.monitor || changed.recordEnable) || !lockedByFreeze(project, changed),
				project.trackById.at(channel.track).name +
					" is frozen or plays a frozen track: unfreeze it to monitor or record");
			if (parameters.contains("midiInput"))
			{
				require(type == TrackType::Midi || type == TrackType::Instrument,
					"only MIDI and instrument tracks have midiInput");
				changed.midiInput = parameters.at("midiInput").get<std::string>();
				require(changed.midiInput == "all" || changed.midiInput == "chordPads" || changed.midiInput == "none" ||
						changed.midiInput.find("/in/") != std::string::npos,
					"midiInput must be all, chordPads, none or a MIDI input's midi.portSettings key");
			}
			if (parameters.contains("latencyCompensation"))
			{
				require(type == TrackType::Midi || type == TrackType::Instrument,
					"only MIDI and instrument tracks have latencyCompensation");
				changed.latencyCompensation = parameters.at("latencyCompensation").get<bool>();
			}
			if (parameters.contains("delay"))
			{
				require(type == TrackType::Audio || type == TrackType::Midi || type == TrackType::Instrument,
					"only audio, MIDI and instrument tracks have a delay");
				changed.delay = parameters.at("delay").get<double>();
				require(std::abs(changed.delay) <= g_maxTrackDelay, "delay must be from -2000 to 2000 ms");
				require(changed.delay == channel.delay || !lockedByFreeze(project, channel),
					project.trackById.at(channel.track).name +
						" is frozen or plays a frozen track, whose freeze file has the delay: unfreeze it to change "
						"it");
			}
			changed.mute = parameters.value("mute", changed.mute);
			changed.solo = parameters.value("solo", changed.solo);
			changed.soloDefeat = parameters.value("soloDefeat", changed.soloDefeat);
			const bool listens = changed.format != ChannelFormat::None || type == TrackType::Vca;
			if (parameters.contains("listen"))
				require(listens, "a MIDI channel has no listen");
			changed.listen = parameters.value("listen", changed.listen) && listens;
			if (parameters.contains("preFaderSlots"))
			{
				require(changed.format != ChannelFormat::None, "a MIDI channel has no preFaderSlots");
				const auto count = parameters.at("preFaderSlots").get<int64_t>();
				requireRange(count, 0, static_cast<int64_t>(g_maxSlots), "preFaderSlots");
				changed.preFaderSlots = static_cast<size_t>(count);
			}
			changed.notes = parameters.value("notes", changed.notes);
			if (parameters.contains("pre") || parameters.contains("eq") || parameters.contains("strip") ||
				parameters.contains("surround") || parameters.contains("speakerStates") ||
				parameters.contains("converter"))
			{
				require(changed.format != ChannelFormat::None,
					"a MIDI channel has no pre, eq or strip section, surround panner, speaker states or format "
					"converter");
				try
				{
					changed.sections = sectionsFromJson(parameters, changed.sections);
				}
				catch (const std::invalid_argument& error)
				{
					throw CommandError(error.what());
				}
			}
			if (parameters.contains("modifiers"))
			{
				require(type == TrackType::Midi || type == TrackType::Instrument,
					"only MIDI and instrument tracks have modifiers");
				try
				{
					changed.modifiers = modifiersFromJson(parameters.at("modifiers"), changed.modifiers);
				}
				catch (const std::invalid_argument& error)
				{
					throw CommandError(error.what());
				}
			}
			if (parameters.contains("inputTransformer"))
			{
				require(type == TrackType::Midi || type == TrackType::Instrument,
					"only MIDI and instrument tracks have an input transformer");
				try
				{
					changed.inputTransformer =
						midi::inputTransformerFromJson(parameters.at("inputTransformer"), changed.inputTransformer);
				}
				catch (const std::invalid_argument& error)
				{
					throw CommandError(error.what());
				}
			}
			for (const char* section : {"midiInserts", "midiSends"})
			{
				if (!parameters.contains(section))
					continue;
				require(type == TrackType::Midi || type == TrackType::Instrument,
					"only MIDI and instrument tracks have MIDI inserts and sends");
				const bool sends = section == std::string("midiSends");
				midi::EffectRack& rack = sends ? changed.midiSends : changed.midiInserts;
				try
				{
					rack = effectRackFromJson(parameters.at(section), rack, sends);
				}
				catch (const std::invalid_argument& error)
				{
					throw CommandError(error.what());
				}
				for (const midi::EffectSlot& slot : rack.slots)
				{
					// A send without an effect plays nowhere, so it makes no send and counts for no loop (#1149).
					require((slot.output == 0 && slot.port.empty()) || !slot.effect.empty(),
						"a MIDI send without an effect has no output");
					const auto target = project.channels.find(slot.output);
					require(slot.output == 0 ||
							(target != project.channels.end() && target->second.instrumentOutput.channel == 0 &&
								hostsInstrument(project.trackById.at(target->second.track).type)),
						"a MIDI send's output must be an instrument track's channel, or 0 for the track's output");
					require(slot.output == 0 || !midiEventLoops(project, changed.id, slot.output),
						"sending channel " + idText(changed.id) + "'s MIDI to " + idText(slot.output) +
							" would make a loop");
				}
			}
			if (parameters.contains("sends"))
				setSends(project, changed, parameters.at("sends"));
			if (parameters.contains("cueSends"))
				setCueSends(project, changed, parameters.at("cueSends"));
			if (parameters.contains("cueSendsBypass"))
			{
				require(changed.format != ChannelFormat::None, "a MIDI channel has no cue sends");
				changed.cueSendsBypass = parameters.at("cueSendsBypass").get<bool>();
			}
			if (parameters.contains("directRouting"))
			{
				setDirectRouting(project, changed, parameters.at("directRouting"));
				require(changed.input == 0 || !routingLoops(project, changed.input, changed.id, &changed),
					"recording channel " + idText(changed.input) + " into " + idText(changed.id) +
						" would make a loop");
			}
			if (const std::optional<DirectRoutingRepeat> repeat = directRoutingRepeat(changed))
				throw CommandError(directRoutingRepeatText(changed.id, *repeat));
			// A MIDI slot's automation goes with its effect when the slot gets another one (or none).
			removeMidiEffectLanes(project, context, channel, changed);
			Channel before = channel;
			if (parameters.contains("from"))
				countFrom(before, parameters.at("from"));
			channel = changed;
			if (channel.instrument != before.instrument) // its side-chain connections go with it (#74)
				disconnectSideChain(project, context, channel.id);
			const std::set<ObjectId> soloed = passOn(project, before, channel.id, parameters, context);
			// Group Channels: Mute Sources as well (reference manual p. 1623): the group channel's mute button mutes
			// the channels directly routed to it, and unmuting it unmutes them, also those muted before. Mute
			// automation doesn't do this.
			if (parameters.contains("mute") && channel.mute != before.mute)
			{
				const TrackType channelType = project.trackById.at(channel.track).type;
				const bool groupChannel = channelType == TrackType::Group || channelType == TrackType::Folder;
				if (groupChannel &&
					context.call("settings.get", {{"key", "audio.groupMuteSources"}}).at("value").get<bool>())
					for (auto& [id, source] : project.channels)
						if (id != channel.id && source.output == channel.id && source.mute != channel.mute)
						{
							source.mute = channel.mute;
							context.emit("channel.changed", {{"channel", toJson(source)}});
						}
			}
			// Exclusive solo (reference manual p. 466): with solo on, every other channel's solo goes off, but for
			// those the solo went on to.
			if (parameters.value("exclusive", false) && parameters.value("solo", false))
				for (auto& [id, other] : project.channels)
					if (id != channel.id && other.solo && soloed.count(id) == 0)
					{
						other.solo = false;
						context.emit("channel.changed", {{"channel", toJson(other)}});
					}
			if (parameters.value("exclusive", false) && parameters.value("solo", false))
				for (auto& [id, folder] : project.trackById)
					if (folder.solo)
					{
						folder.solo = false;
						context.emit("track.changed", {{"track", toJson(folder)}});
					}
			Json result = {{"channel", toJson(channel)}};
			context.emit("channel.changed", result);
			return result;
		}

		// Deactivate All Mute, Solo or Listen States (reference manual pp. 58, 466). Solo takes solo defeat along.
		Json deactivateAll(Project& project, CommandContext& context)
		{
			const std::string state = context.parameters().at("state").get<std::string>();
			require(state == "mute" || state == "solo" || state == "listen", "state must be mute, solo or listen");
			Json channels = Json::array();
			for (auto& [id, channel] : project.channels)
			{
				const Channel before = channel;
				if (state == "mute")
					channel.mute = false;
				else if (state == "listen")
					channel.listen = false;
				else
					channel.solo = channel.soloDefeat = false;
				if (channel == before)
					continue;
				context.emit("channel.changed", {{"channel", toJson(channel)}});
				channels.push_back(id);
			}
			// The folders' own buttons (#2726).
			Json tracks = Json::array();
			for (auto& [id, track] : project.trackById)
			{
				const Track before = track;
				if (state == "mute")
					track.mute = false;
				else if (state == "solo")
					track.solo = false;
				if (track == before)
					continue;
				context.emit("track.changed", {{"track", toJson(track)}});
				tracks.push_back(id);
			}
			return {{"channels", std::move(channels)}, {"tracks", std::move(tracks)}};
		}

		BusDirection busDirection(const Json& name)
		{
			return name.get<std::string>() == "input" ? BusDirection::Input : BusDirection::Output;
		}

		void announceBusses(const std::vector<Bus>& previous, const std::vector<Bus>& current, CommandContext& context)
		{
			const auto find = [](const std::vector<Bus>& busses, ObjectId id)
			{ return std::find_if(busses.begin(), busses.end(), [id](const Bus& bus) { return bus.id == id; }); };
			for (const Bus& bus : current)
			{
				const auto match = find(previous, bus.id);
				if (match == previous.end())
				{
					context.emit("bus.added", {{"bus", toJson(bus)}});
				}
				else if (!(*match == bus))
				{
					// Processing-only steps bring the whole bus, so views need no full project read for them.
					Bus exceptProcessing = *match;
					exceptProcessing.volume = bus.volume;
					exceptProcessing.sections = bus.sections;
					std::string event = "bus.changed";
					if (exceptProcessing == bus)
						event = match->sections == bus.sections ? "bus.volume.changed" : "bus.sections.changed";
					context.emit(event, {{"bus", toJson(bus)}});
				}
			}
			for (const Bus& bus : previous)
				if (find(current, bus.id) == current.end())
					context.emit("bus.removed", {{"bus", bus.id}});
		}

		void announceCues(
			const std::vector<CueMix>& previous, const std::vector<CueMix>& current, CommandContext& context)
		{
			const auto find = [](const std::vector<CueMix>& cues, ObjectId id)
			{ return std::find_if(cues.begin(), cues.end(), [id](const CueMix& cue) { return cue.id == id; }); };
			for (const CueMix& cue : current)
			{
				const auto match = find(previous, cue.id);
				if (match == previous.end())
					context.emit("cue.added", {{"cue", toJson(cue)}});
				else if (!(*match == cue))
					context.emit("cue.changed", {{"cue", toJson(cue)}});
			}
			for (const CueMix& cue : previous)
				if (find(current, cue.id) == current.end())
					context.emit("cue.removed", {{"cue", cue.id}, {"slot", cue.slot}});
		}

		void checkBus(const Project& project, const Bus& bus)
		{
			const std::string problem = busProblem(project, bus);
			require(problem.empty(), problem);
		}

		// "Stereo In", then "Stereo In 2" and so on.
		std::string uniqueBusName(const Project& project, const std::string& base)
		{
			const auto taken = [&project](const std::string& name)
			{
				return std::any_of(
					project.busses.begin(), project.busses.end(), [&name](const Bus& bus) { return bus.name == name; });
			};
			std::string name = base;
			for (int n = 2; taken(name); ++n)
				name = base + " " + std::to_string(n);
			return name;
		}

		// A format at the start of a bus name: "Mono", "Stereo", "5.1".
		std::string formatLabel(ChannelFormat format)
		{
			std::string label = formatName(format);
			label[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(label[0])));
			return label;
		}

		Json addBus(Project& project, CommandContext& context)
		{
			const Json& parameters = context.parameters();
			Bus bus;
			bus.parent = parameters.value("parent", ObjectId{0});
			const Bus* parent = busOrNull(project, bus.parent);
			const bool channelParent =
				project.channels.count(bus.parent) != 0 && isSendDestination(project, bus.parent);
			require(bus.parent == 0 || parent != nullptr || channelParent,
				"a child bus's parent must be a top-level bus or a group or effect channel");
			require(parameters.contains("direction") || bus.parent != 0, "a bus needs a direction: input or output");
			bus.direction = parent != nullptr ? parent->direction : BusDirection::Output;
			if (parameters.contains("direction"))
				bus.direction = busDirection(parameters.at("direction"));
			ChannelFormat parentFormat = ChannelFormat::None;
			if (parent != nullptr)
				parentFormat = parent->format;
			else if (channelParent)
				parentFormat = project.channels.at(bus.parent).format;
			bus.format = channelFormat(parameters, ChannelFormat::Stereo);
			bus.ports = parameters.value("ports", std::vector<std::string>());
			if (parameters.contains("parentChannels")) // without a parent, checkBus refuses them
				bus.parentChannels = parentChannelsFromJson(parameters.at("parentChannels"));
			if (bus.parent != 0)
			{
				require(parent == nullptr || parent->parent == 0, "a child bus's parent must be a top-level bus");
				if (!parameters.contains("parentChannels"))
					// The speakers both formats have.
					for (const Speaker speaker : speakers(bus.format))
					{
						const std::vector<Speaker>& available = speakers(parentFormat);
						const auto found = std::find(available.begin(), available.end(), speaker);
						require(found != available.end(),
							std::string("the parent doesn't have the speakers of a ") + formatName(bus.format) +
								" bus; give parentChannels");
						bus.parentChannels.push_back(static_cast<int>(found - available.begin()));
					}
			}
			checkBus(project, bus);
			if (parameters.contains("name"))
			{
				bus.name = parameters.at("name").get<std::string>();
			}
			else if (bus.parent != 0)
			{
				std::string names;
				for (const int channel : bus.parentChannels)
					names.append(names.empty() ? "" : " ")
						.append(speakerName(speakers(parentFormat)[static_cast<size_t>(channel)]));
				bus.name = uniqueBusName(project, formatLabel(bus.format) + " (" + names + ")");
			}
			else
			{
				bus.name = uniqueBusName(
					project, formatLabel(bus.format) + (bus.direction == BusDirection::Input ? " In" : " Out"));
			}
			bus.id = project.newId();
			project.busses.push_back(bus);
			keepMainMix(project); // the first output bus
			Json result = {{"bus", toJson(project.busses.back())}};
			context.emit("bus.added", result);
			return result;
		}

		Json setBus(Project& project, CommandContext& context)
		{
			const Json& parameters = context.parameters();
			const std::vector<Bus> previous = project.busses;
			Bus& bus = findBus(project, parameters.at("bus").get<ObjectId>());
			if (parameters.contains("name"))
				bus.name = parameters.at("name").get<std::string>();
			if (parameters.contains("ports"))
				bus.ports = parameters.at("ports").get<std::vector<std::string>>();
			if (parameters.contains("volume"))
				bus.volume = std::clamp(parameters.at("volume").get<double>(), g_minChannelVolume, project.maxVolume);
			if (parameters.contains("preFaderSlots"))
			{
				require(static_cast<bool>(insertChain(project, bus.id)), "only a top-level bus has preFaderSlots");
				const auto count = parameters.at("preFaderSlots").get<int64_t>();
				requireRange(count, 0, static_cast<int64_t>(g_maxSlots), "preFaderSlots");
				bus.preFaderSlots = static_cast<size_t>(count);
			}
			if (parameters.contains("writeAutomation"))
			{
				bus.writeAutomation = parameters.at("writeAutomation").get<bool>();
				// As a track's: turning Write Automation on turns reading on for the bus's lanes (p. 871).
				if (bus.writeAutomation)
					for (auto& entry : project.automation)
						if (AutomationLane& lane = entry.second; lane.bus == bus.id && !lane.read)
						{
							lane.read = true;
							context.emit("automationLane.changed", {{"lane", toJson(lane)}});
						}
			}
			try
			{
				if (parameters.contains("directRouting"))
					changeHardwareRouting(bus, parameters.at("directRouting"));
				bus.sections = sectionsFromJson(parameters, bus.sections);
			}
			catch (const std::invalid_argument& error)
			{
				throw CommandError(error.what());
			}

			if (parameters.contains("mainMix"))
			{
				require(parameters.at("mainMix").get<bool>(), "make another bus the main mix instead");
				require(bus.direction == BusDirection::Output, "only an output bus can be the main mix");
				for (Bus& other : project.busses)
					other.mainMix = false;
				bus.mainMix = true;
			}
			checkBus(project, bus);
			announceBusses(previous, project.busses, context);
			return {{"bus", toJson(bus)}};
		}

		Json removeBus(Project& project, CommandContext& context)
		{
			const ObjectId id = context.parameters().at("bus").get<ObjectId>();
			findBus(project, id);
			const std::vector<Bus> previous = project.busses;
			std::vector<ObjectId> gone; // the bus and its children
			for (const Bus& bus : project.busses)
				if (bus.id == id || bus.parent == id)
					gone.push_back(bus.id);
			project.busses.erase(std::remove_if(project.busses.begin(), project.busses.end(),
									 [id](const Bus& bus) { return bus.id == id || bus.parent == id; }),
				project.busses.end());
			keepMainMix(project);
			disconnect(project, gone, context);
			announceBusses(previous, project.busses, context);
			return Json::object();
		}

		void checkCuePorts(const CueMix& cue)
		{
			require(cue.ports.empty() || cue.ports.size() == static_cast<size_t>(channelCount(cue.format)),
				"a cue mix needs one port per channel of its format");
		}

		CueMix& findCue(Project& project, int64_t slot)
		{
			const auto found = std::find_if(project.cueMixes.begin(), project.cueMixes.end(),
				[slot](const CueMix& cue) { return cue.slot == slot; });
			require(found != project.cueMixes.end(), "no cue mix in slot " + std::to_string(slot));
			return *found;
		}

		Json addCue(Project& project, CommandContext& context)
		{
			const Json& parameters = context.parameters();
			require(project.cueMixes.size() < g_maxCueMixes, "the project already has eight cue mixes");
			CueMix cue;
			cue.id = project.newId();
			std::array<bool, g_maxCueMixes> used{};
			for (const CueMix& existing : project.cueMixes)
				if (existing.slot >= 1 && existing.slot <= g_maxCueMixes)
					used[existing.slot - 1] = true;
			for (size_t slot = 0; slot < used.size(); ++slot)
				if (!used[slot])
				{
					cue.slot = static_cast<uint8_t>(slot + 1);
					break;
				}
			cue.format = channelFormat(parameters, ChannelFormat::Stereo);
			cue.ports = parameters.value("ports", std::vector<std::string>());
			checkCuePorts(cue);
			cue.name = parameters.value("name", "Cue " + std::to_string(cue.slot));
			project.cueMixes.push_back(cue);
			std::sort(project.cueMixes.begin(), project.cueMixes.end(),
				[](const CueMix& a, const CueMix& b) { return a.slot < b.slot; });
			Json result = {{"cue", toJson(cue)}};
			context.emit("cue.added", result);
			return result;
		}

		Json setCue(Project& project, CommandContext& context)
		{
			const Json& parameters = context.parameters();
			CueMix& cue = findCue(project, parameters.at("slot").get<int64_t>());
			if (parameters.contains("name"))
				cue.name = parameters.at("name").get<std::string>();
			if (parameters.contains("format") || parameters.contains("channels"))
				cue.format = channelFormat(parameters, cue.format);
			if (parameters.contains("ports"))
				cue.ports = parameters.at("ports").get<std::vector<std::string>>();
			else if (!cue.ports.empty() && cue.ports.size() != static_cast<size_t>(channelCount(cue.format)))
				cue.ports.clear();
			checkCuePorts(cue);
			Json result = {{"cue", toJson(cue)}};
			context.emit("cue.changed", result);
			return result;
		}

		Json removeCue(Project& project, CommandContext& context)
		{
			const int64_t slot = context.parameters().at("slot").get<int64_t>();
			const CueMix& cue = findCue(project, slot);
			const ObjectId id = cue.id;
			project.cueMixes.erase(std::remove_if(project.cueMixes.begin(), project.cueMixes.end(),
									   [slot](const CueMix& other) { return other.slot == slot; }),
				project.cueMixes.end());
			for (auto& [channelId, channel] : project.channels)
			{
				CueSend& send = channel.cueSends[static_cast<size_t>(slot - 1)];
				if (send == CueSend{})
					continue;
				send = CueSend{};
				context.emit("channel.changed", {{"channel", toJson(channel)}});
				(void)channelId;
			}
			context.emit("cue.removed", {{"cue", id}, {"slot", slot}});
			return Json::object();
		}

		// cue.applyToSends: one of the cue mix context menu's functions (reference manual pp. 530-532), on the cue
		// sends of the given channels, for one cue mix (cue) or all of them (allCues).
		Json applyToSends(Project& project, CommandContext& context)
		{
			const Json& parameters = context.parameters();
			const std::vector<ObjectId> channels = parameters.at("channels").get<std::vector<ObjectId>>();
			require(!channels.empty(), "no channels given");
			const std::string action = parameters.at("action").get<std::string>();
			std::vector<int64_t> slots;
			if (parameters.value("allCues", false))
			{
				for (const CueMix& cue : project.cueMixes)
					slots.push_back(cue.slot);
			}
			else
			{
				require(parameters.contains("cue"), "cue or allCues is required");
				const int64_t slot = parameters.at("cue").get<int64_t>();
				require(std::any_of(project.cueMixes.begin(), project.cueMixes.end(),
							[slot](const CueMix& cue) { return cue.slot == slot; }),
					"no cue mix in slot " + std::to_string(slot));
				slots.push_back(slot);
			}
			const bool relative = parameters.value("relative", false);
			const double level = parameters.value("level", 0.0);
			Json changed = Json::array();
			for (const ObjectId id : channels)
			{
				const auto found = project.channels.find(id);
				require(found != project.channels.end(), "no channel " + idText(id));
				Channel& channel = found->second;
				if (channel.format == ChannelFormat::None)
					continue; // a MIDI or VCA channel has no cue sends
				for (const int64_t slot : slots)
				{
					CueSend& send = channel.cueSends[static_cast<size_t>(slot - 1)];
					if (action == "changeLevels")
					{
						send.level = relative ? std::clamp(send.level + level, g_minChannelVolume, project.maxVolume)
											  : std::clamp(level, g_minChannelVolume, project.maxVolume);
					}
					else if (action == "useMixLevels") // the fader's level, pre-fader, so the mix doesn't move it
					{
						send.level = std::clamp(channel.volume, g_minChannelVolume, project.maxVolume);
						send.preFader = true;
					}
					else if (action == "usePanSettings")
					{
						send.pan = std::clamp(channel.pan, -1.0, 1.0);
					}
					else if (action == "activate")
					{
						send.on = true;
					}
					else if (action == "deactivate")
					{
						send.on = false;
					}
					else // reset
					{
						send.on = false;
						send.level = 0.0;
						send.preFader = false;
					}
				}
				context.emit("channel.changed", {{"channel", toJson(channel)}});
				changed.push_back(id);
			}
			return {{"channels", std::move(changed)}};
		}

		// The names bus.rename gives: the name as given, then counting up its number or its capital letter.
		std::vector<std::string> nameSeries(const std::string& name, size_t count)
		{
			size_t digits = name.size();
			while (digits > 0 && std::isdigit(static_cast<unsigned char>(name[digits - 1])) != 0)
				--digits;
			std::vector<std::string> names;
			if (digits < name.size())
			{
				const size_t width = name.size() - digits;
				require(width <= 18, "the number at the end of name is too long");
				const uint64_t first = std::stoull(name.substr(digits));
				for (size_t i = 0; i < count; ++i)
				{
					std::string number = std::to_string(first + i);
					if (number.size() < width)
						number.insert(0, width - number.size(), '0');
					names.push_back(name.substr(0, digits) + number);
				}
				return names;
			}
			const char last = name.empty() ? '\0' : name.back();
			require(name.size() >= 2 && name[name.size() - 2] == ' ' && last >= 'A' && last <= 'Z',
				"name must end in a number, or in a space and a capital letter");
			require(static_cast<size_t>(last - 'A') + count <= 26, "letters only go up to Z");
			for (size_t i = 0; i < count; ++i)
				names.push_back(name.substr(0, name.size() - 1) + static_cast<char>(last + static_cast<int>(i)));
			return names;
		}

		Json renameBusses(Project& project, CommandContext& context)
		{
			const Json& parameters = context.parameters();
			const auto ids = parameters.at("busses").get<std::vector<ObjectId>>();
			require(!ids.empty(), "busses must not be empty");
			std::vector<size_t> places; // in project.busses
			for (const ObjectId id : ids)
				places.push_back(static_cast<size_t>(&findBus(project, id) - project.busses.data()));
			// From the first one given down the list, then from the top.
			const size_t start = places.front();
			const size_t size = project.busses.size();
			const auto distance = [start, size](size_t place) { return (place + size - start) % size; };
			std::sort(
				places.begin(), places.end(), [&distance](size_t a, size_t b) { return distance(a) < distance(b); });
			places.erase(std::unique(places.begin(), places.end()), places.end());
			const std::vector<std::string> names = nameSeries(parameters.at("name").get<std::string>(), places.size());
			const std::vector<Bus> previous = project.busses;
			Json renamed = Json::array();
			for (size_t i = 0; i < places.size(); ++i)
			{
				project.busses[places[i]].name = names[i];
				renamed.push_back(toJson(project.busses[places[i]]));
			}
			announceBusses(previous, project.busses, context);
			return {{"busses", std::move(renamed)}};
		}

		Json remapPorts(Project& project, CommandContext& context)
		{
			const Json& parameters = context.parameters();
			const BusDirection direction = busDirection(parameters.at("direction"));
			const Json& ports = parameters.at("ports");
			for (const auto& [from, to] : ports.items())
				require(to.is_string(), "ports." + from + " must be a string: the name of a port");
			const auto remap = [&ports](std::vector<std::string>& mapping)
			{
				for (std::string& port : mapping)
					if (const auto to = ports.find(port); to != ports.end())
						port = to->get<std::string>();
			};
			const std::vector<Bus> previous = project.busses;
			Json changed = Json::array();
			for (Bus& bus : project.busses)
			{
				if (bus.direction != direction)
					continue;
				const Bus before = bus;
				remap(bus.ports);
				for (HardwareRoute& route : bus.directRouting.destinations)
					remap(route.ports);
				if (!(bus == before))
					changed.push_back(toJson(bus));
			}
			const std::vector<CueMix> previousCues = project.cueMixes;
			Json changedCues = Json::array();
			for (CueMix& cue : project.cueMixes)
			{
				if (direction != BusDirection::Output)
					break; // cue mixes only play to outputs
				const CueMix before = cue;
				remap(cue.ports);
				if (!(cue == before))
					changedCues.push_back(toJson(cue));
			}
			announceBusses(previous, project.busses, context);
			announceCues(previousCues, project.cueMixes, context);
			return {{"busses", std::move(changed)}, {"cueMixes", std::move(changedCues)}};
		}

		// The busses of a direction as a preset has them: top-level busses with their child busses. With mainMix, an
		// output bus also says whether it is the main mix, which a preset leaves out (its first output bus is) but the
		// last used bus configuration keeps (audio.lastBusConfiguration).
		Json presetBusses(const Project& project, BusDirection direction, bool mainMix = false)
		{
			Json busses = Json::array();
			for (const Bus& bus : project.busses)
			{
				if (bus.direction != direction || bus.parent != 0)
					continue;
				Json children = Json::array();
				for (const Bus& child : project.busses)
					if (child.parent == bus.id)
					{
						Json entry = {{"name", child.name}, {"format", formatName(child.format)},
							{"parentChannels", child.parentChannels}, {"volume", child.volume}};
						if (!(child.sections == ChannelSections{}))
							entry.update(toJson(child.sections, true));
						children.push_back(std::move(entry));
					}
				Json entry = {{"name", bus.name}, {"format", formatName(bus.format)}, {"ports", bus.ports},
					{"children", std::move(children)}, {"volume", bus.volume}};
				if (bus.direction == BusDirection::Output)
					entry["directRouting"] = toJson(bus).at("directRouting");
				if (!(bus.sections == ChannelSections{}))
					entry.update(toJson(bus.sections, true));
				if (mainMix)
					entry["mainMix"] = bus.mainMix;
				busses.push_back(std::move(entry));
			}
			return busses;
		}

		// The project's bus configuration, as project.new keeps it (audio.lastBusConfiguration): a preset's busses of
		// both directions, and which output bus is the main mix.
		Json busConfiguration(const Project& project)
		{
			return {{directionName(BusDirection::Input), presetBusses(project, BusDirection::Input)},
				{directionName(BusDirection::Output), presetBusses(project, BusDirection::Output, true)}};
		}

		// The user's own presets of a direction, by name.
		Json userPresets(BusDirection direction, CommandContext& context)
		{
			const Json presets = context.call("settings.get", {{"key", "audio.busPresets"}}).at("value");
			const Json mine = presets.value(directionName(direction), Json::object());
			return mine.is_object() ? mine : Json::object();
		}

		// Standard presets, those from the device's ports, then the user's own, which hide the others of their name.
		Json busPresets(BusDirection direction, CommandContext& context)
		{
			const Json user = userPresets(direction, context);
			const bool input = direction == BusDirection::Input;
			const std::string suffix = input ? " In" : " Out";
			Json presets = Json::array();
			const auto add = [&user, &presets](const std::string& name, const std::string& kind, Json busses)
			{
				if (kind == "user" || !user.contains(name))
					presets.push_back({{"name", name}, {"kind", kind}, {"busses", std::move(busses)}});
			};
			for (const ChannelFormat format :
				{ChannelFormat::Mono, ChannelFormat::Stereo, ChannelFormat::Surround51, ChannelFormat::Surround71})
				add(formatLabel(format), "standard",
					Json::array({{{"name", formatLabel(format) + suffix}, {"format", formatName(format)},
						{"ports", Json::array()}, {"children", Json::array()}}}));

			const Json device = context.call("audio.ports");
			std::vector<std::string> ports;
			for (const Json& port : device.at(input ? "inputs" : "outputs"))
				ports.push_back(port.at("name").get<std::string>());
			for (const size_t width : {size_t{1}, size_t{2}})
			{
				const size_t count = ports.size() / width;
				if (count == 0)
					continue;
				const ChannelFormat format = width == 1 ? ChannelFormat::Mono : ChannelFormat::Stereo;
				Json busses = Json::array();
				for (size_t i = 0; i < count; ++i)
					busses.push_back({{"name", formatLabel(format) + suffix + " " + std::to_string(i + 1)},
						{"format", formatName(format)},
						{"ports",
							std::vector<std::string>(ports.begin() + static_cast<std::ptrdiff_t>(i * width),
								ports.begin() + static_cast<std::ptrdiff_t>((i + 1) * width))},
						{"children", Json::array()}});
				add(std::to_string(count) + " " + formatLabel(format) + suffix + (count == 1 ? "" : "s"), "hardware",
					std::move(busses));
			}
			for (const auto& [name, busses] : user.items())
				add(name, "user", busses);
			return presets;
		}

		// Replaces the project's busses of a direction with a preset's, as busPresets lists them. Channels that used
		// the old busses move to the new bus at the same place among those of the direction, or to none (inputs) or
		// the main mix (outputs) if there is none. Returns the channels that changed.
		std::vector<ObjectId> applyPreset(Project& project, BusDirection direction, const Json& busses)
		{
			std::vector<Bus> created;
			try
			{
				const auto format = [](const Json& item)
				{ return formatFromName(item.at("format").get<std::string>()).value_or(ChannelFormat::None); };
				for (const Json& item : busses)
				{
					const ObjectId parent = project.newId();
					created.push_back({parent, item.at("name").get<std::string>(), direction, format(item),
						item.value("ports", std::vector<std::string>()), 0, {}, false,
						std::clamp(item.value("volume", 0.0), g_minChannelVolume, project.maxVolume),
						sectionsFromJson(item)});
					if (item.contains("directRouting"))
						changeHardwareRouting(created.back(), item.at("directRouting"));
					for (const Json& child : item.value("children", Json::array()))
						created.push_back({project.newId(), child.at("name").get<std::string>(), direction,
							format(child), {}, parent, parentChannelsFromJson(child.at("parentChannels")), false,
							std::clamp(child.value("volume", 0.0), g_minChannelVolume, project.maxVolume),
							sectionsFromJson(child)});
				}
			}
			catch (const Json::exception& error)
			{
				throw CommandError(std::string("the preset is invalid: ") + error.what());
			}
			catch (const std::invalid_argument& error)
			{
				throw CommandError(std::string("the preset is invalid: ") + error.what());
			}

			// Group/effect children belong to their track, not to the hardware configuration.
			const auto hardware = [&project, direction](const Bus& bus)
			{ return bus.direction == direction && project.channels.count(bus.parent) == 0; };
			std::vector<ObjectId> old; // the hardware busses of the direction, in order
			for (const Bus& bus : project.busses)
				if (hardware(bus))
					old.push_back(bus.id);
			const auto first = std::find_if(project.busses.begin(), project.busses.end(), hardware);
			const auto at = first - project.busses.begin();
			project.busses.erase(
				std::remove_if(project.busses.begin(), project.busses.end(), hardware), project.busses.end());
			project.busses.insert(project.busses.begin() + at, created.begin(), created.end());
			// The automation lanes of the replaced busses go with them, as when a bus is removed.
			for (auto lane = project.automation.begin(); lane != project.automation.end();)
				lane = std::find(old.begin(), old.end(), lane->second.bus) != old.end() ? project.automation.erase(lane)
																						: std::next(lane);
			// So do their plugins: presets keep no inserts.
			for (auto slot = project.slots.begin(); slot != project.slots.end();)
				slot = std::find(old.begin(), old.end(), slot->second.channel) != old.end() ? project.slots.erase(slot)
																							: std::next(slot);
			for (const Bus& bus : created)
			{
				const std::string problem = busProblem(project, bus);
				require(problem.empty(), "the preset is invalid: " + problem);
			}
			keepMainMix(project);

			std::vector<ObjectId> changed;
			for (auto& [id, channel] : project.channels)
				for (ObjectId* end : {&channel.input, &channel.output})
				{
					const auto place = std::find(old.begin(), old.end(), *end);
					if (place == old.end())
						continue;
					const auto index = static_cast<size_t>(place - old.begin());
					const ObjectId fallback = end == &channel.output ? mainMix(project) : 0;
					*end = index < created.size() ? created[index].id : fallback;
					channel.inputChannel = singleInputChannel(project, channel);
					if (changed.empty() || changed.back() != id)
						changed.push_back(id);
				}
			return changed;
		}

		// Gives the busses of a direction the last used bus configuration (audio.lastBusConfiguration), for a new
		// project: a configuration that doesn't work, e.g. edited by hand, leaves the busses as they are and warns.
		void applyBusConfiguration(Project& project, BusDirection direction, const Json& configuration)
		{
			// The setting's schema asks for an object and no more, so every member of it is read defensively: a bad
			// value may not throw here, where the engine's first project is made.
			if (!configuration.is_object())
				return;
			const std::string name = directionName(direction);
			const Json busses = configuration.value(name, Json());
			if (!busses.is_array())
				return; // nothing was used yet
			// The busses it already has stay, with their ids: a new project then numbers its objects as one without
			// a configuration does, which clients that compare ids across projects (channel.pasteSettings) rely on.
			if (busses == presetBusses(project, direction, direction == BusDirection::Output))
				return;
			Project withConfiguration = project;
			try
			{
				applyPreset(withConfiguration, direction, busses);
			}
			catch (const CommandError& error)
			{
				logging::warning("The last used {} bus configuration isn't applied: {}", name, error.what());
				return;
			}
			if (direction == BusDirection::Output)
			{
				// The main mix, which a preset leaves out: the output bus that had it among the top-level ones. Only
				// true counts, as for any member that a hand-edited configuration may give another type.
				const auto main = std::find_if(busses.begin(), busses.end(),
					[](const Json& item) { return item.is_object() && item.value("mainMix", Json()) == true; });
				const auto mainIndex = static_cast<size_t>(std::distance(busses.begin(), main));
				size_t index = 0;
				for (Bus& bus : withConfiguration.busses)
				{
					if (bus.direction != BusDirection::Output || bus.parent != 0)
						continue;
					bus.mainMix = index == mainIndex;
					++index;
				}
				keepMainMix(withConfiguration);
			}
			project = std::move(withConfiguration);
		}

		Json applyBusPreset(Project& project, CommandContext& context)
		{
			const Json& parameters = context.parameters();
			const BusDirection direction = busDirection(parameters.at("direction"));
			const auto name = parameters.at("name").get<std::string>();
			const Json presets = busPresets(direction, context);
			const auto preset = std::find_if(
				presets.begin(), presets.end(), [&name](const Json& entry) { return entry.at("name") == name; });
			require(preset != presets.end(), std::string("no ") + directionName(direction) + " bus preset " + name);
			const std::vector<Bus> previous = project.busses;
			const std::vector<ObjectId> channels = applyPreset(project, direction, preset->at("busses"));
			announceBusses(previous, project.busses, context);
			for (const ObjectId id : channels)
				context.emit("channel.changed", {{"channel", toJson(project.channels.at(id))}});
			Json result = Json::array();
			for (const Bus& bus : project.busses)
				if (bus.direction == direction)
					result.push_back(toJson(bus));
			return {{"busses", std::move(result)}};
		}

		// mediaFolder is where media are copied to with copy, or empty if the project has no project folder yet.
		Json addMedia(Project& project, CommandContext& context, const std::filesystem::path& mediaFolder)
		{
			const Json& parameters = context.parameters();
			MediaFile media;
			media.path = parameters.at("path").get<std::string>();
			require(!media.path.empty(), "path must not be empty");
			const bool copy = parameters.value("copy", false);
			require(!copy || !mediaFolder.empty(), "save the project first: media are copied into its project folder");
			const auto given = std::count_if(g_mediaProperties.begin(), g_mediaProperties.end(),
				[&parameters](const char* name) { return parameters.contains(name); });
			require(given == 0 || given == 3,
				"give sampleRate, channels and length together, or none of them to read them from the file");
			bool silent = false; // a video file with no audio stream
			if (given == 3)
			{
				media.sampleRate = parameters.at("sampleRate").get<double>();
				media.channels = parameters.at("channels").get<int>();
				media.length = parameters.at("length").get<int64_t>();
			}
			else
			{
				try
				{
					const AudioFileInfo info = AudioFileReader::open(media.path)->info();
					media.sampleRate = info.sampleRate;
					media.channels = info.channels;
					media.length = info.frames;
				}
				catch (const AudioFileError& error)
				{
					// Silent picture is common in film work: a file with a video stream and no audio it can read.
					std::optional<VideoStream> video;
					try
					{
						video = detail::readVideoStream(media.path);
					}
					catch (const AudioFileError&)
					{
						video.reset();
					}
					if (!video)
						throw CommandError(error.what());
					media.sampleRate = project.sampleRate;
					media.channels = 0;
					media.length = 0;
					media.video = video;
					silent = true;
				}
			}
			// The file's video stream, when it has one (#198): read from its headers even when the audio values were
			// given, as for a file that is still being recorded; a file that can't be opened has none.
			if (!silent)
			{
				try
				{
					media.video = detail::readVideoStream(media.path);
				}
				catch (const AudioFileError&)
				{
					media.video = std::nullopt; // a file that can't be read has no video stream
				}
			}
			require(media.sampleRate > 0.0, "sampleRate must be positive");
			if (!silent)
				requireRange(media.channels, 1, g_maxAudioChannels, "channels");
			require(media.length >= 0, "length must not be negative");
			withinLongest(project, time::TimeBase::Linear, media.length, "length");
			if (copy)
			{
				std::error_code error;
				require(std::filesystem::is_regular_file(std::filesystem::u8path(media.path), error),
					"can't copy " + media.path + ": there is no such file");
			}
			media.id = project.newId();
			project.media[media.id] = media;
			Json result = {{"media", toJson(media)}};
			context.emit("media.added", result);
			return result;
		}

		// The same file, by any path to it. Files that don't exist (yet) are compared by their absolute paths.
		bool sameFile(const std::string& first, const std::string& second)
		{
			const std::filesystem::path a = std::filesystem::u8path(first);
			const std::filesystem::path b = std::filesystem::u8path(second);
			std::error_code error;
			if (std::filesystem::equivalent(a, b, error))
				return true;
			std::error_code errorA;
			std::error_code errorB;
			const std::filesystem::path absoluteA = std::filesystem::absolute(a, errorA);
			const std::filesystem::path absoluteB = std::filesystem::absolute(b, errorB);
			return !errorA && !errorB && absoluteA.lexically_normal() == absoluteB.lexically_normal();
		}

		// A new file for media.convert and media.stretch: never one of the project's media files, the source among
		// them, which writing would destroy beyond what undo can bring back.
		void requireNewMediaPath(const Project& project, const std::string& path)
		{
			require(!path.empty(), "path must not be empty");
			for (const auto& [id, media] : project.media)
				require(!sameFile(path, media.path), "path is media file " + idText(id) + "; choose a new file");
		}

		// Creates path if there is no file there yet and says whether it did; false if a file is already there.
		// Throws CommandError if it can't be created for another reason.
		bool createNewFile(const std::string& path)
		{
			if (detail::openFile(path, "wbx"))
				return true;
			const std::string problem = detail::lastError();
			std::error_code error;
			if (std::filesystem::exists(std::filesystem::u8path(path), error))
				return false;
			throw CommandError("can't create " + path + ": " + problem);
		}

		// media.relink; openedProject is the open project's ProjectModel::openedRevision.
		Json relinkMedia(Project& project, CommandContext& context, uint64_t openedProject)
		{
			const Json& parameters = context.parameters();
			// Files found or copied for another project don't belong to this one.
			const bool otherProject =
				parameters.contains("project") && parameters.at("project").get<uint64_t>() != openedProject;
			Json relinked = Json::array();
			Json skipped = Json::array();
			std::set<ObjectId> shortened;
			for (const Json& entry : parameters.at("files"))
			{
				const ObjectId id = entry.at("media").get<ObjectId>();
				const std::string path = entry.at("path").get<std::string>();
				require(!path.empty(), "path must not be empty");
				if (otherProject)
				{
					skipped.push_back(id);
					continue;
				}
				if (entry.contains("from"))
				{
					const auto found = project.media.find(id);
					if (found == project.media.end() || found->second.path != entry.at("from").get<std::string>())
					{
						skipped.push_back(id);
						continue;
					}
				}
				MediaFile& media = find(project.media, id, "media file");
				// An entry with length is skipped, not refused, if its file went or doesn't fit (any more).
				const bool checked = entry.contains("length");
				std::optional<VideoStream> video;
				try
				{
					video = detail::readVideoStream(path);
				}
				catch (const AudioFileError&)
				{
					video = std::nullopt;
				}
				std::optional<AudioFileInfo> info;
				if (media.channels == 0)
				{
					if (checked)
					{
						skipped.push_back(id);
						continue;
					}
					require(video.has_value(), path + " has no video stream");
				}
				else
				{
					AudioFileInfo audioInfo;
					try
					{
						audioInfo = AudioFileReader::open(path)->info();
					}
					catch (const AudioFileError& error)
					{
						if (!checked)
							throw CommandError(error.what());
						skipped.push_back(id);
						continue;
					}
					if (checked &&
						(audioInfo.frames <= 0 || audioInfo.sampleRate != media.sampleRate ||
							audioInfo.channels != media.channels ||
							audioInfo.frames != entry.at("length").get<int64_t>()))
					{
						skipped.push_back(id);
						continue;
					}
					require(audioInfo.frames > 0, path + " has no sample frames");
					require(audioInfo.sampleRate == media.sampleRate && audioInfo.channels == media.channels,
						path + " has " + std::to_string(audioInfo.channels) + " channels at " +
							std::to_string(std::llround(audioInfo.sampleRate)) + " Hz, media file " + idText(id) + " " +
							std::to_string(media.channels) + " at " + std::to_string(std::llround(media.sampleRate)) +
							" Hz");
					info = audioInfo;
				}
				bool playsVideo = false;
				for (const auto& [eventId, event] : project.videoEvents)
				{
					if (event.media != id)
						continue;
					playsVideo = true;
					if (!video)
					{
						if (!checked)
							throw CommandError(path + " has no video stream");
						playsVideo = false;
						break;
					}
					if (event.offset >= video->frames)
					{
						if (!checked)
							throw CommandError(path + " has " + std::to_string(video->frames) +
								" frames, too few for video event " + idText(eventId) + " starting at frame " +
								std::to_string(event.offset));
						playsVideo = false;
						break;
					}
				}
				if (!playsVideo && checked &&
					std::any_of(project.videoEvents.begin(), project.videoEvents.end(),
						[id](const auto& entry) { return entry.second.media == id; }))
				{
					skipped.push_back(id);
					continue;
				}
				media.path = path;
				media.video = video;
				if (info)
				{
					// A file within media.locate's tolerance has another length than project.xml gave (#506); what
					// played past a shorter file's end is trimmed, so that the events stay within their clips.
					const time::Samples length = withinLongest(project, time::TimeBase::Linear, info->frames, "length");
					if (length < media.length)
						shortened.insert(id);
					media.sampleRate = info->sampleRate;
					media.length = length;
				}
				context.emit("media.changed", {{"media", toJson(media)}});
				relinked.push_back(id);
			}
			requireProcessedSourcesMatch(project);
			trimUsesToMedia(project, context, shortened);
			return {{"relinked", std::move(relinked)}, {"skipped", std::move(skipped)}};
		}

		// media.convert's job: writes the converted file on the job's thread, then adds it as a media file in one
		// undo step when it finishes. A cancelled or failed conversion removes the file it wrote.
		Json startConvertMedia(const Project& project, Jobs& jobs, uint64_t opened, CommandContext& context)
		{
			const Json& parameters = context.parameters();
			const MediaFile& source = find(project.media, parameters.at("media").get<ObjectId>(), "media file");
			const std::string path = parameters.at("path").get<std::string>();
			requireNewMediaPath(project, path);
			require(!jobs.writesFile(std::filesystem::u8path(path)),
				"path " + path + " is being written by another job; choose a new file");
			const double sampleRate = parameters.value("sampleRate", project.sampleRate);
			require(sampleRate > 0.0, "sampleRate must be positive");
			const ObjectId mediaId = source.id;
			const std::string from = source.path;
			return Json{{"job",
				jobs.start(
					"media.convert",
					[mediaId, from, path, sampleRate, opened](JobContext& job)
					{
						std::vector<std::string> written;
						try
						{
							const std::string detail = std::filesystem::u8path(path).filename().u8string();
							job.checkCancelled();
							job.progress(0.0, detail);
							job.checkCancelled();
							// Only a file this job created is removed again if the conversion fails.
							if (createNewFile(path))
								written.push_back(path);
							convertSampleRate(from, {path}, sampleRate,
								[&](double fraction)
								{
									job.checkCancelled();
									job.progress(fraction, detail);
									job.checkCancelled();
								});
							job.checkCancelled();
							if (!projectStillOpen(job, opened))
								throw std::runtime_error("another project was opened meanwhile");
							return job.command(
								"media.finishConvert", {{"media", mediaId}, {"from", from}, {"path", path}});
						}
						catch (...)
						{
							removeFiles(written);
							throw;
						}
					},
					std::filesystem::u8path(path).parent_path(), nullptr, nullptr, std::filesystem::u8path(path))}};
		}

		Json finishConvertMedia(Project& project, CommandContext& context)
		{
			const Json& parameters = context.parameters();
			const ObjectId id = parameters.at("media").get<ObjectId>();
			const MediaFile& source = find(project.media, id, "media file");
			require(source.path == parameters.at("from").get<std::string>(),
				"media file " + idText(id) + " changed meanwhile");
			MediaFile media;
			media.path = parameters.at("path").get<std::string>();
			requireNewMediaPath(project, media.path);
			try
			{
				const AudioFileInfo info = AudioFileReader::open(media.path)->info();
				media.sampleRate = info.sampleRate;
				media.channels = info.channels;
				media.length = info.frames;
			}
			catch (const AudioFileError& error)
			{
				throw CommandError(error.what());
			}
			media.id = project.newId();
			project.media[media.id] = media;
			Json result = {{"media", toJson(media)}};
			context.emit("media.added", result);
			return result;
		}

		Json stretchMedia(Project& project, CommandContext& context)
		{
			const Json& parameters = context.parameters();
			const MediaFile& source = find(project.media, parameters.at("media").get<ObjectId>(), "media file");
			MediaFile media;
			media.path = parameters.at("path").get<std::string>();
			requireNewMediaPath(project, media.path);
			dsp::StretchSettings settings;
			settings.ratio = parameters.value("ratio", 1.0);
			settings.semitones = parameters.value("semitones", 0.0);
			settings.cents = parameters.value("cents", 0.0);
			settings.preserveFormants = parameters.value("formants", false);
			const dsp::StretchAlgorithm algorithm = stretchAlgorithmFrom(parameters, {});
			settings.preset = algorithm.preset;
			settings.spectral = algorithm.spectral;
			settings.formantShift = algorithm.formantShift;
			settings.mode =
				dsp::stretchModeFromString(parameters.value("mode", "offline")).value_or(dsp::StretchMode::Offline);
			const dsp::StretchLimits limits = dsp::stretchLimits(settings.preset, dsp::StretchMode::Offline);
			require(settings.ratio >= limits.minRatio && settings.ratio <= limits.maxRatio,
				"ratio must be between 0.1 and " + std::to_string(std::lround(limits.maxRatio)));
			require(std::abs(settings.semitones + (settings.cents / 100.0)) <= dsp::g_maxPitchSemitones,
				"the pitch shift must be within 48 semitones either way");
			try
			{
				const AudioFileInfo info = dsp::stretchFile(source.path, media.path, settings);
				media.sampleRate = info.sampleRate;
				media.channels = info.channels;
				media.length = info.frames;
			}
			catch (const AudioFileError& error)
			{
				throw CommandError(error.what());
			}
			catch (const std::invalid_argument& error) // settings out of the real-time range
			{
				throw CommandError(error.what());
			}
			media.id = project.newId();
			project.media[media.id] = media;
			Json result = {{"media", toJson(media)}};
			context.emit("media.added", result);
			return result;
		}

		Json removeMedia(Project& project, CommandContext& context)
		{
			const ObjectId id = context.parameters().at("media").get<ObjectId>();
			find(project.media, id, "media file");
			for (const auto& [clipId, clip] : project.clips)
			{
				const std::vector<ObjectId> pasted = offlineMediaIds(clip.processes);
				require(clip.media != id && clip.sourceMedia != id &&
						std::find(pasted.begin(), pasted.end(), id) == pasted.end(),
					"media file " + idText(id) + " is used by clip " + idText(clipId));
			}
			for (const auto& [eventId, event] : project.videoEvents)
				require(event.media != id, "media file " + idText(id) + " is used by video event " + idText(eventId));
			project.media.erase(id);
			context.emit("media.removed", {{"media", id}});
			return Json::object();
		}

		Json addClip(Project& project, CommandContext& context)
		{
			const Json& parameters = context.parameters();
			Clip clip;
			clip.media = parameters.at("media").get<ObjectId>();
			const MediaFile& media = find(project.media, clip.media, "media file");
			clip.name = parameters.value("name", std::filesystem::path(media.path).stem().string());
			clip.id = project.newId();
			project.clips[clip.id] = clip;
			Json result = {{"clip", toJson(project, clip)}};
			context.emit("clip.added", result);
			return result;
		}

		Json removeClip(Project& project, CommandContext& context)
		{
			const ObjectId id = context.parameters().at("clip").get<ObjectId>();
			find(project.clips, id, "clip");
			forEveryAudioEvent(project, [id](const AudioEvent& event)
				{ require(event.clip != id, "clip " + idText(id) + " is used by audio event " + idText(event.id)); });
			for (const auto& entry : project.channels)
			{
				const Channel& channel = entry.second; // C++17 lambdas can't capture structured bindings
				forEveryInstrumentClip(channel,
					[&](ObjectId clip)
					{
						require(clip != id,
							"clip " + idText(id) + " is played by " + (channel.sample == id ? "sampler" : "drum") +
								" track " + idText(channel.track));
					});
			}
			project.clips.erase(id);
			context.emit("clip.removed", {{"clip", id}});
			return Json::object();
		}

		// Checks an audio event against its track and clip; fills in the length if it is 0.
		void checkAudioEvent(Project& project, AudioEvent& event)
		{
			require(project.trackById.at(event.track).type == TrackType::Audio,
				"audio events can only be on an audio track");
			const MediaFile& media = project.media.at(find(project.clips, event.clip, "clip").media);
			require(event.offset >= 0, "offset must not be negative");
			require(event.offset < media.length, "offset is beyond the end of the clip");
			if (event.length == 0)
				event.length = media.length - event.offset;
			require(event.length > 0, "length must be positive");
			require(event.length <= media.length - event.offset,
				"the event must stay within its clip (" + std::to_string(media.length) + " sample frames)");
			require(event.volume >= g_minEventVolume && event.volume <= g_maxEventVolume,
				"volume must be from -144 to 6 dB");
		}

		Json addAudioEvent(Project& project, CommandContext& context)
		{
			const Json& parameters = context.parameters();
			AudioEvent event;
			event.track = parameters.at("track").get<ObjectId>();
			const Track& track = find(project.trackById, event.track, "track");
			event.position = position(project, track, parameters.at("position"), "position");
			event.clip = parameters.at("clip").get<ObjectId>();
			event.offset = parameters.value("offset", time::Samples{0});
			event.length = parameters.value("length", time::Samples{0});
			event.volume = parameters.value("volume", 0.0);
			event.mute = parameters.value("mute", false);
			event.lane = parameters.value("lane", 0);
			event.independent = parameters.value("globalTranspose", std::string("follow")) == "independent";
			if (parameters.contains("part"))
			{
				event.part = parameters.at("part").get<ObjectId>();
				require(find(project.audioParts, event.part, "audio part").track == event.track,
					"audio part " + std::to_string(event.part) + " is on another track");
			}
			require(!parameters.contains("length") || event.length > 0, "length must be positive");
			checkAudioEvent(project, event);
			if (parameters.contains("snapPoint") && !parameters.at("snapPoint").is_null())
			{
				event.snapPoint = parameters.at("snapPoint").get<time::Samples>();
				require(*event.snapPoint >= event.offset && *event.snapPoint < event.offset + event.length,
					"snapPoint must be inside the event");
			}
			event.id = project.newId();
			project.audioEvents[event.id] = event;
			Json result = {{"event", toJson(event)}};
			context.emit("audioEvent.added", result);
			return result;
		}

		// A MIDI part's or an audio event's rootKey and globalTranspose, as midiPart.set and audioEvent.set take them.
		void setGlobalTranspose(const Json& parameters, int& rootKey, bool& independent)
		{
			if (parameters.contains("rootKey"))
			{
				const std::string name = parameters.at("rootKey").get<std::string>();
				const std::optional<int> key = rootKeyFromName(name);
				require(key.has_value(), "unknown root key " + name);
				rootKey = key.value_or(-1);
			}
			if (parameters.contains("globalTranspose"))
			{
				const std::string mode = parameters.at("globalTranspose").get<std::string>();
				require(mode == "follow" || mode == "independent", "globalTranspose must be follow or independent");
				independent = mode == "independent";
			}
		}

		Json setAudioEvent(Project& project, CommandContext& context, bool follow)
		{
			const Json& parameters = context.parameters();
			AudioEvent& event = find(project.audioEvents, parameters.at("event").get<ObjectId>(), "audio event");
			AudioEvent changed = event;
			if (parameters.contains("position"))
				changed.position =
					position(project, project.trackById.at(event.track), parameters.at("position"), "position");
			changed.clip = parameters.value("clip", event.clip);
			changed.offset = parameters.value("offset", event.offset);
			changed.length = parameters.value("length", event.length);
			changed.volume = parameters.value("volume", event.volume);
			changed.mute = parameters.value("mute", event.mute);
			setGlobalTranspose(parameters, changed.rootKey, changed.independent);
			if (parameters.contains("transpose"))
			{
				const auto semitones = parameters.at("transpose").get<int64_t>();
				requireRange(semitones, -24, 24, "transpose");
				changed.transpose = static_cast<int>(semitones);
			}
			require(changed.length > 0, "length must be positive");
			checkAudioEvent(project, changed);
			if (follow && changed.position != event.position)
				followEvent(project, event.track, event.position, eventEnd(project, event), changed.position, context);
			event = changed;
			Json result = {{"event", toJson(event)}};
			context.emit("audioEvent.changed", result);
			return result;
		}

		Json removeAudioEvent(Project& project, CommandContext& context)
		{
			const ObjectId id = context.parameters().at("event").get<ObjectId>();
			find(project.audioEvents, id, "audio event");
			project.audioEvents.erase(id);
			for (auto& [otherId, other] : project.audioEvents)
				if (other.crossfade.from == id)
				{
					other.crossfade = Crossfade();
					context.emit("audioEvent.changed", {{"event", toJson(other)}});
				}
			context.emit("audioEvent.removed", {{"event", id}});
			return Json::object();
		}

		Json addMidiPart(Project& project, CommandContext& context)
		{
			const Json& parameters = context.parameters();
			MidiPart part;
			part.track = parameters.at("track").get<ObjectId>();
			const Track& track = find(project.trackById, part.track, "track");
			require(track.type == TrackType::Midi || track.type == TrackType::Instrument,
				"MIDI parts can only be on a MIDI or instrument track");
			part.position = position(project, track, parameters.at("position"), "position");
			part.length = withinLongest(project, track.timeBase, parameters.at("length").get<int64_t>(), "length");
			require(part.length > 0, "length must be positive");
			part.name = parameters.value("name", track.name);
			part.lane = parameters.value("lane", 0);
			part.pattern = parameters.value("pattern", ObjectId{0});
			require(part.pattern == 0 || project.patterns.count(part.pattern) != 0,
				"no pattern " + std::to_string(part.pattern));
			const ObjectId id = part.id = project.newId();
			project.midiParts[id] = std::move(part);
			context.emit("midiPart.added", {{"part", toJson(project.midiParts.at(id))}});
			// A pattern of another track plays as the copy on the part's, which the result names.
			midi::adoptPatterns(project, context);
			return {{"part", toJson(project.midiParts.at(id))}};
		}

		Json addAudioPart(Project& project, CommandContext& context)
		{
			const Json& parameters = context.parameters();
			AudioPart part;
			part.track = parameters.at("track").get<ObjectId>();
			const Track& track = find(project.trackById, part.track, "track");
			require(track.type == TrackType::Audio, "audio parts can only be on an audio track");
			part.position = position(project, track, parameters.at("position"), "position");
			part.length = withinLongest(project, track.timeBase, parameters.at("length").get<int64_t>(), "length");
			require(part.length > 0, "length must be positive");
			part.name = parameters.value("name", track.name);
			part.lane = parameters.value("lane", 0);
			part.id = project.newId();
			project.audioParts[part.id] = part;
			Json result = {{"part", toJson(part)}};
			context.emit("audioPart.added", result);
			return result;
		}

		Json setMidiPart(Project& project, CommandContext& context, bool follow)
		{
			const Json& parameters = context.parameters();
			MidiPart& part = find(project.midiParts, parameters.at("part").get<ObjectId>(), "MIDI part");
			const Track& track = project.trackById.at(part.track);
			const time::Position newPosition = parameters.contains("position")
				? position(project, track, parameters.at("position"), "position")
				: part.position;
			const int64_t length = parameters.contains("length")
				? withinLongest(project, track.timeBase, parameters.at("length").get<int64_t>(), "length")
				: part.length;
			require(length > 0, "length must be positive");
			if (follow && newPosition != part.position)
				followEvent(project, part.track, part.position, partEnd(part), newPosition, context);
			part.position = newPosition;
			part.length = length;
			part.name = parameters.value("name", part.name);
			for (const auto& [key, value] :
				{std::pair{"transpose", &part.transpose}, std::pair{"velocity", &part.velocity}})
				if (parameters.contains(key))
				{
					const auto number = parameters.at(key).get<int64_t>();
					requireRange(number, -127, 127, key);
					*value = static_cast<int>(number);
				}
			setGlobalTranspose(parameters, part.rootKey, part.independent);
			if (parameters.contains("pattern"))
			{
				const auto pattern = parameters.at("pattern").get<ObjectId>();
				require(pattern == 0 || project.patterns.count(pattern) != 0, "no pattern " + std::to_string(pattern));
				// Another pattern, or none, plays from the part's start.
				if (pattern != part.pattern)
					part.patternOffset = 0;
				part.pattern = pattern;
			}
			context.emit("midiPart.changed", {{"part", toJson(part)}});
			// A pattern of another track plays as the copy on the part's, which the result names.
			midi::adoptPatterns(project, context);
			return {{"part", toJson(part)}};
		}

		Json removeMidiPart(Project& project, CommandContext& context)
		{
			const ObjectId id = context.parameters().at("part").get<ObjectId>();
			find(project.midiParts, id, "MIDI part");
			project.midiParts.erase(id);
			context.emit("midiPart.removed", {{"part", id}});
			return Json::object();
		}

		double unitValue(const Json& item, const char* key, const std::string& name)
		{
			const double value = item.at(key).get<double>();
			require(value >= 0.0 && value <= 1.0, name + "." + key + " must be 0 to 1");
			return value;
		}

		Json addNotes(Project& project, CommandContext& context)
		{
			const Json& parameters = context.parameters();
			MidiPart& part = find(project.midiParts, parameters.at("part").get<ObjectId>(), "MIDI part");
			std::vector<Note> notes;
			const Json& items = parameters.at("notes");
			for (size_t i = 0; i < items.size(); ++i)
			{
				const Json& item = items[i];
				const std::string name = "notes[" + std::to_string(i) + "]";
				Note note;
				note.position = item.at("position").get<time::Ticks>();
				note.length = item.at("length").get<time::Ticks>();
				require(note.position >= 0, name + ".position must not be negative");
				require(note.length > 0, name + ".length must be positive");
				withinLongest(project, time::TimeBase::Musical, note.position, name + ".position");
				withinLongest(project, time::TimeBase::Musical, note.length, name + ".length");
				requireRange(item.at("pitch").get<int64_t>(), 0, 127, name + ".pitch");
				requireRange(item.value("channel", int64_t{0}), 0, 15, name + ".channel");
				note.pitch = item.at("pitch").get<uint8_t>();
				note.channel = item.value("channel", uint8_t{0});
				note.velocity = static_cast<uint16_t>(std::lround(unitValue(item, "velocity", name) * g_maxVelocity));
				if (item.contains("releaseVelocity"))
					note.releaseVelocity =
						static_cast<uint16_t>(std::lround(unitValue(item, "releaseVelocity", name) * g_maxVelocity));
				if (item.contains("probability"))
					note.probability = unitValue(item, "probability", name);
				note.velocityVariance = item.value("velocityVariance", 0.0);
				require(std::abs(note.velocityVariance) <= 1.0, name + ".velocityVariance must be -1 to 1");
				requireRange(item.value("voice", int64_t{-1}), -1, 3, name + ".voice");
				note.voice = static_cast<int8_t>(item.value("voice", -1));
				note.mute = item.value("mute", false);
				note.articulations = item.value("articulations", std::vector<std::string>());
				note.mutedArticulations = mutedArticulationsFrom(item, note, name);
				if (item.contains("lyric"))
					note.lyric = lyricFromJson(item.at("lyric"), name + ".lyric");
				note.expressions = expressionsFromJson(
					item.value("expressions", Json::array()), name + ".expressions", longestProjectTicks(project));
				note.releaseLength = item.value("releaseLength", time::Ticks{0});
				require(note.releaseLength >= 0, name + ".releaseLength must not be negative");
				withinLongest(project, time::TimeBase::Musical, note.releaseLength, name + ".releaseLength");
				notes.push_back(note);
			}
			Json added = Json::array();
			for (Note& note : notes)
			{
				note.id = project.newId();
				part.notes[note.id] = note;
				added.push_back(toJson(note));
			}
			context.emit("note.added", {{"part", part.id}, {"notes", added}});
			return {{"notes", added}};
		}
	}

	std::vector<std::string> mutedArticulationsFrom(const Json& item, const Note& note, const std::string& name)
	{
		const auto has = [&note](const std::string& each)
		{ return std::find(note.articulations.begin(), note.articulations.end(), each) != note.articulations.end(); };
		std::vector<std::string> muted;
		if (!item.contains("mutedArticulations"))
		{
			for (const std::string& each : note.mutedArticulations)
				if (has(each) && std::find(muted.begin(), muted.end(), each) == muted.end())
					muted.push_back(each);
			return muted;
		}
		for (const std::string& each : item.at("mutedArticulations").get<std::vector<std::string>>())
		{
			std::string message = name;
			message.append(".mutedArticulations: ").append(each).append(" isn't one of the note's articulations");
			require(has(each), message);
			if (std::find(muted.begin(), muted.end(), each) == muted.end())
				muted.push_back(each);
		}
		return muted;
	}

	Controller controllerFrom(const Json& item, const std::string& name)
	{
		const std::optional<ControllerType> parsed =
			controllerTypeFromName(item.value("type", std::string("controller")));
		if (!parsed.has_value())
			throw CommandError(name +
				".type must be controller, pitchBend, channelPressure, polyPressure, program, sysEx, articulation, "
				"registered, assignable, text, lyrics, smf or dynamics");
		const ControllerType type = *parsed;
		const auto needs = [&](const char* key) { require(item.contains(key), name + "." + key + " is required"); };
		if (hasNumber(type))
		{
			needs("number");
			const bool parameter = type == ControllerType::Registered || type == ControllerType::Assignable;
			requireRange(item.at("number").get<int64_t>(), 0, parameter ? g_maxParameterNumber : 127, name + ".number");
		}
		if (type == ControllerType::Articulation)
		{
			needs("articulation");
			require(!item.at("articulation").get<std::string>().empty(), name + ".articulation must not be empty");
		}
		else if (type == ControllerType::Dynamics)
		{
			needs("dynamics");
			const std::string symbol = item.at("dynamics").get<std::string>();
			require(midi::dynamicsFromName(symbol).has_value(), name + ".dynamics: no dynamics symbol " + symbol);
		}
		else if (type == ControllerType::Text || type == ControllerType::Lyrics)
		{
			needs("text");
		}
		else if (type == ControllerType::Smf)
		{
			needs("number");
			const int64_t meta = item.at("number").get<int64_t>();
			requireRange(meta, 0, 127, name + ".number");
			require(meta != midifile::g_metaEndOfTrack, name + ".number can't be the end of track, 47");
			const auto data = item.value("data", std::vector<int64_t>());
			require(std::all_of(data.begin(), data.end(), [](int64_t byte) { return byte >= 0 && byte < 0x100; }),
				name + ".data bytes must be 0 to 255");
		}
		else if (type != ControllerType::Program && type != ControllerType::SysEx)
		{
			needs("value");
			unitValue(item, "value", name);
		}
		if (type == ControllerType::Program && item.contains("bank"))
			requireRange(item.at("bank").get<int64_t>(), 0, g_maxBank, name + ".bank");
		if (type == ControllerType::SysEx)
		{
			needs("data");
			const auto data = item.at("data").get<std::vector<int64_t>>();
			require(data.size() >= 2 && data.front() == 0xF0 && data.back() == 0xF7,
				name + ".data must start with 0xF0 and end with 0xF7");
			require(
				std::all_of(data.begin() + 1, data.end() - 1, [](int64_t byte) { return byte >= 0 && byte < 0x80; }),
				name + ".data bytes between 0xF0 and 0xF7 must be 0 to 127");
		}
		if (item.contains("curve"))
		{
			require(canCurve(type), name + ".curve doesn't apply to " + controllerTypeName(type) + " events");
			const std::string curve = item.at("curve").get<std::string>();
			require(curve == "step" || curve == "ramp", name + ".curve must be step or ramp");
		}
		if (item.contains("bend"))
		{
			require(canCurve(type), name + ".bend doesn't apply to " + controllerTypeName(type) + " events");
			const double bend = item.at("bend").get<double>();
			require(bend >= -1.0 && bend <= 1.0, name + ".bend must be from -1 to 1");
		}
		requireRange(item.value("channel", int64_t{0}), 0, 15, name + ".channel");
		Controller controller = controllerFromJson(item);
		controller.position = item.at("position").get<time::Ticks>();
		require(controller.position >= 0, name + ".position must not be negative");
		return controller;
	}

	namespace
	{
		Json addControllers(Project& project, CommandContext& context)
		{
			const Json& parameters = context.parameters();
			MidiPart& part = find(project.midiParts, parameters.at("part").get<ObjectId>(), "MIDI part");
			std::vector<Controller> controllers;
			const Json& items = parameters.at("controllers");
			controllers.reserve(items.size());
			const ControllerCurve defaultCurve = controllerCurveFromName(
				context.call("settings.get", {{"key", "midi.newControllerEvents"}}).at("value").get<std::string>())
													 .value_or(ControllerCurve::Step);
			for (size_t i = 0; i < items.size(); ++i)
			{
				Controller controller = controllerFrom(items[i], "controllers[" + std::to_string(i) + "]");
				if (!items[i].contains("curve") && canCurve(controller.type))
					controller.curve = defaultCurve;
				controllers.push_back(std::move(controller));
			}
			Json added = Json::array();
			for (Controller& controller : controllers)
			{
				// Snap Pitchbend Events (pp. 1173-1176): a pitchbend event added snaps to the track's semitones grid.
				midi::snapPitchbendValue(project, part, controller);
				controller.id = project.newId();
				part.controllers[controller.id] = controller;
				added.push_back(toJson(controller));
			}
			context.emit("controller.added", {{"part", part.id}, {"controllers", added}});
			return {{"controllers", added}};
		}

		// Removes notes or controllers from a part; every id must be in it.
		template <typename Map> Json removeFromPart(
			Project& project, CommandContext& context, Map MidiPart::* member, const char* key, const char* what)
		{
			const Json& parameters = context.parameters();
			MidiPart& part = find(project.midiParts, parameters.at("part").get<ObjectId>(), "MIDI part");
			Map& objects = part.*member;
			const auto ids = parameters.at(key).get<std::vector<ObjectId>>();
			for (const ObjectId id : ids)
				require(objects.count(id) != 0,
					std::string("no ") + what + " " + idText(id) + " in MIDI part " + idText(part.id));
			for (const ObjectId id : ids)
				objects.erase(id);
			context.emit(std::string(what) + ".removed", {{"part", part.id}, {key, ids}});
			return Json::object();
		}

		// What project.changed announces.
		template <typename Settings> Json projectSettingsJson(const Settings& settings)
		{
			Json json = {{"name", settings.name}, {"sampleRate", settings.sampleRate},
				{"autoFades", toJson(settings.autoFades)}, {"panLaw", panLawName(settings.panLaw)},
				{"maxVolume", settings.maxVolume}, {"colors", toJson(settings.colors)},
				{"rootKey", rootKeyName(settings.rootKey)}};
			json.update(toJson(settings.setup));
			return json;
		}

		// The ruler follows a new project time format (#78, reference manual p. 69), and its grid with it (#413): the
		// snap settings take that format, here rather than in the UI, so that snapping is the same with and without
		// one.
		void followTimeFormat(Project& project, const std::string& before, CommandContext& context)
		{
			if (project.setup.timeFormat == before)
				return;
			const std::optional<GridFormat> format = gridFormatFromName(project.setup.timeFormat);
			if (!format || *format == project.snap.format)
				return;
			project.snap.format = *format;
			context.emit("snap.changed", toJson(project.snap));
		}

		Json setProject(Project& project, CommandContext& context)
		{
			const Json& parameters = context.parameters();
			const double sampleRate = parameters.value("sampleRate", project.sampleRate);
			require(sampleRate >= g_lowestSampleRate && sampleRate <= g_highestSampleRate,
				"sampleRate must be from " + std::to_string(static_cast<int>(g_lowestSampleRate)) + " to " +
					std::to_string(static_cast<int>(g_highestSampleRate)) + " Hz");
			const double maxVolume = parameters.value("maxVolume", project.maxVolume);
			require(maxVolume == 6.0 || maxVolume == 12.0, "maxVolume must be 6 or 12 dB");
			ProjectSetup setup;
			try
			{
				setup = projectSetupFromJson(parameters, project.setup);
			}
			catch (const std::invalid_argument& problem)
			{
				throw CommandError(problem.what());
			}
			// Fixed tempo or tempo track mode (reference manual p. 1446): the tempo of the other mode waits in
			// otherTempo.
			const time::TempoMap tempoBefore = project.tempo;
			const bool tempoModeBefore = project.tempoTrackActive;
			if (parameters.value("tempoTrackActive", project.tempoTrackActive) != project.tempoTrackActive)
			{
				std::swap(project.tempo, project.otherTempo);
				project.tempoTrackActive = !project.tempoTrackActive;
			}
			// The first tempo and signature, which the transport bar shows: the fixed tempo, or the tempo track's
			// first event; tempo.* and signature tracks edit the rest.
			std::vector<time::TempoPoint> tempo = project.tempo.points();
			tempo.front().bpm = parameters.value("tempo", tempo.front().bpm);
			require(tempo.front().bpm >= time::g_minBpm && tempo.front().bpm <= time::g_maxBpm,
				"tempo must be from 1 to 999 BPM");
			std::vector<time::SignatureChange> signatures = project.signatures.changes();
			if (const auto signature = parameters.find("signature"); signature != parameters.end())
			{
				const int numerator = signature->at("numerator").get<int>();
				const int denominator = signature->at("denominator").get<int>();
				require(numerator >= 1 && numerator <= 99, "the signature's numerator must be from 1 to 99");
				require(
					denominator == 1 || denominator == 2 || denominator == 4 || denominator == 8 || denominator == 16,
					"the signature's denominator must be 1, 2, 4, 8 or 16");
				signatures.front().signature = {numerator, denominator};
			}
			const time::TempoMap tempoMap(tempo);
			const time::SignatureMap signatureMap(signatures);
			project.tempo = tempoMap;
			project.signatures = signatureMap;
			if (project.tempo != tempoBefore || project.tempoTrackActive != tempoModeBefore)
				tempoChanged(project, tempoBefore, context);
			project.name = parameters.value("name", project.name);
			if (parameters.contains("panLaw"))
				project.panLaw = panLawFromName(parameters.at("panLaw").get<std::string>()).value_or(project.panLaw);
			project.maxVolume = maxVolume;
			if (parameters.contains("rootKey"))
			{
				const std::string name = parameters.at("rootKey").get<std::string>();
				const std::optional<int> key = rootKeyFromName(name);
				require(key.has_value(), "unknown root key " + name);
				project.rootKey = key.value_or(-1);
			}
			if (parameters.contains("colors"))
			{
				require(!parameters.at("colors").empty(), "a color set has at least one color");
				for (const Json& item : parameters.at("colors"))
					require(isColor(item.at("color").get<std::string>()), "colors must be #rrggbb");
				project.colors = colorsFromJson(parameters.at("colors"));
			}
			const std::string timeFormat = project.setup.timeFormat;
			project.setup = std::move(setup);
			followTimeFormat(project, timeFormat, context);
			// Faders, send levels and side-chain levels above a lower maximum come down to it.
			const auto lower = [maxVolume](std::vector<SideChainSource>& sources)
			{
				bool lowered = false;
				for (SideChainSource& source : sources)
					if (source.level > maxVolume)
					{
						source.level = maxVolume;
						lowered = true;
					}
				return lowered;
			};
			const std::vector<Bus> busses = project.busses;
			for (Bus& bus : project.busses)
			{
				bus.volume = std::min(bus.volume, maxVolume);
				lower(bus.stripSideChain);
			}
			announceBusses(busses, project.busses, context);
			for (auto& [id, slot] : project.slots)
				if (lower(slot.sideChain))
					context.emit("plugin.changed", {{"slot", toJson(slot)}});
			// The modulators' side-chain levels come down to it too (#187, pp. 1075-1076).
			bool modulatorsLowered = false;
			for (Modulator& modulator : project.modulators)
				modulatorsLowered = lower(modulator.sideChain) || modulatorsLowered;
			if (modulatorsLowered)
				context.emit("modulators.changed", {{"modulators", modulatorsJson(project)}});
			for (auto& [id, channel] : project.channels)
			{
				const Channel before = channel;
				lower(channel.instrumentSideChain);
				lower(channel.stripSideChain);
				channel.volume = std::min(channel.volume, maxVolume);
				for (Send& send : channel.sends)
					send.level = std::min(send.level, maxVolume);
				for (CueSend& send : channel.cueSends)
					send.level = std::min(send.level, maxVolume);
				if (!(channel == before))
					context.emit("channel.changed", {{"channel", toJson(channel)}});
			}
			// And volume automation (#961): the project's file checks it against the fader top, and a trim curve
			// (#122) against the whole range either way.
			const double span = maxVolume - g_minChannelVolume;
			for (auto& [id, lane] : project.automation)
			{
				if (lane.target.type != AutomationTargetType::Volume &&
					lane.target.type != AutomationTargetType::SendLevel)
					continue;
				bool lowered = false;
				for (auto& [pointId, point] : lane.points)
					if (point.value > maxVolume)
					{
						point.value = maxVolume;
						lowered = true;
					}
				for (auto& [pointId, point] : lane.trim)
					if (std::abs(point.value) > span)
					{
						point.value = std::clamp(point.value, -span, span);
						lowered = true;
					}
				if (lowered)
					context.emit("automationLane.changed", {{"lane", toJson(lane)}});
			}
			if (sampleRate != project.sampleRate)
				changeSampleRate(project, sampleRate, context);
			context.emit("project.changed", projectSettingsJson(project));
			return Json::object();
		}
	}

	void followAutomation(Project& project, ObjectId track, const time::Position& from, const time::Position& end,
		const time::Position& to, CommandContext& context)
	{
		followEvent(project, track, from, end, to, context);
	}

	Json automationTargetSchema()
	{
		const Json idSchema = {{"type", "integer"}};
		return objectSchema(
			{{"type",
				 enumSchema({"volume", "pan", "panLeft", "panRight", "mute", "instrument", "plugin", "strip",
					 "controller", "pitchBend", "channelPressure", "midiEffect", "polyPressure", "sendLevel", "sendOn",
					 "sendPreFader", "directRoute"})},
				{"parameter", idSchema}, {"slot", idSchema}, {"number", idSchema}, {"channel", idSchema}},
			{"type"});
	}

	bool hasStepCurve(const Project& project, const AutomationLane& lane)
	{
		return stepCurve(project, lane);
	}

	namespace
	{
		// The undo step each command records, as shown in the history.
		struct ActionName
		{
			const char* command;
			const char* action;
		};

		constexpr ActionName g_actions[] = {
			{"project.set", "Change project"},
			{"bus.add", "Add bus"},
			{"bus.set", "Change bus"},
			{"bus.remove", "Remove bus"},
			{"bus.rename", "Rename busses"},
			{"bus.remapPorts", "Remap ports"},
			{"bus.applyPreset", "Apply bus preset"},
			{"cue.add", "Add cue mix"},
			{"cue.set", "Change cue mix"},
			{"cue.remove", "Remove cue mix"},
			{"cue.applyToSends", "Apply to Cue Sends"},
			{"track.add", "Add track"},
			{"track.set", "Change track"},
			{"track.move", "Move track"},
			{"track.remove", "Remove track"},
			{"track.removeEmpty", "Remove empty tracks"},
			{"track.duplicate", "Duplicate track"},
			{"videoEvent.add", "Add video event"},
			{"videoEvent.set", "Change video event"},
			{"videoEvent.remove", "Remove video event"},
			{"video.adoptFrameRate", "Adopt frame rate from video"},
			{"channel.set", "Change channel"},
			{"channel.deactivateAll", "Deactivate all states"},
			{"parameter.set", "Change parameter"},
			{"quickControl.assign", "Assign quick control"},
			{"quickControl.set", "Change quick control"},
			{"quickControl.clear", "Remove all quick control assignments"},
			{"quickControl.loadDefaults", "Get default quick controls"},
			{"instrument.loadProgram", "Load program"},
			{"instrument.setOutputActive", "Activate instrument output"},
			{"instrument.setSideChain", "Change instrument side-chain"},
			{"channel.setSideChain", "Change channel strip side-chain"},
			{"plugin.insert", "Insert plugin"},
			{"plugin.remove", "Remove plugin"},
			{"plugin.move", "Move plugin"},
			{"plugin.copy", "Copy plugin"},
			{"plugin.set", "Change plugin"},
			{"plugin.compare", "Switch plugin A/B settings"},
			{"plugin.finishCompare", "Switch plugin A/B settings"},
			{"plugin.applyCompare", "Apply plugin settings to A and B"},
			{"plugin.finishApplyCompare", "Apply plugin settings to A and B"},
			{"plugin.finishPresetLoad", "Load plugin preset"},
			{"media.add", "Add media file"},
			{"media.convert", "Convert media file"},
			{"media.stretch", "Stretch media file"},
			{"media.remove", "Remove media file"},
			{"media.relink", "Relink media files"},
			{"clip.add", "Add clip"},
			{"clip.remove", "Remove clip"},
			{"audioEvent.add", "Add audio event"},
			{"audioEvent.set", "Change audio event"},
			{"audioEvent.remove", "Remove audio event"},
			{"audioEvent.setFades", "Change fades"},
			{"clip.setFades", "Change clip fades"},
			{"crossfade.set", "Crossfade"},
			{"crossfade.remove", "Remove crossfades"},
			{"autoFades.set", "Change auto fades"},
			{"audioPart.add", "Add audio part"},
			{"midiPart.add", "Add MIDI part"},
			{"midiPart.set", "Change MIDI part"},
			{"midiPart.remove", "Remove MIDI part"},
			{"note.add", "Add notes"},
			{"note.remove", "Remove notes"},
			{"note.move", "Move notes"},
			{"note.set", "Change notes"},
			{"note.replaceExpression", "Change note expression"},
			{"note.split", "Split notes"},
			{"note.glue", "Glue notes"},
			{"lyrics.set", "Change lyrics"},
			{"lyrics.enter", "Enter lyrics"},
			{"lyrics.clear", "Clear lyrics"},
			{"note.voicing", "Change chord"},
			{"controller.add", "Add controllers"},
			{"controller.remove", "Remove controllers"},
			{"controller.set", "Change controllers"},
			{"marker.add", "Add marker"},
			{"marker.put", "Set marker"},
			{"marker.set", "Change marker"},
			{"marker.remove", "Remove markers"},
			{"marker.renumber", "Renumber markers"},
			{"marker.import", "Import markers"},
			{"tempo.add", "Add tempo event"},
			{"tempo.set", "Change tempo events"},
			{"tempo.remove", "Remove tempo events"},
			{"tempo.tap", "Tap tempo"},
			{"tempo.import", "Import tempo track"},
			{"tempo.fromMidi", "Calculate tempo from MIDI"},
			{"tempo.detect", "Detect tempo"},
			{"signature.add", "Add time signature event"},
			{"signature.set", "Change time signature events"},
			{"signature.remove", "Remove time signature events"},
			{"marker.activateTrack", "Activate marker track"},
			{"arranger.add", "Add arranger event"},
			{"arranger.set", "Change arranger event"},
			{"arranger.remove", "Remove arranger events"},
			{"arranger.addChain", "Add arranger chain"},
			{"arranger.setChain", "Change arranger chain"},
			{"arranger.removeChain", "Remove arranger chain"},
			{"transpose.add", "Add transpose event"},
			{"transpose.set", "Change transpose events"},
			{"transpose.remove", "Remove transpose events"},
			{"transpose.setTrack", "Change transpose track"},
			{"transpose.assignRootKey", "Set root key for unassigned events"},
			{"chord.add", "Add chord track event"},
			{"chord.set", "Change chord track events"},
			{"chord.remove", "Remove chord track events"},
			{"chord.setTrack", "Change chord track"},
			{"chord.follow", "Follow chord track"},
			{"chord.toMidi", "Chords to MIDI"},
			{"chord.toEffect", "Assign Chords to MIDI Effect"},
			{"chord.fromMidi", "Create chord events"},
			{"chord.fromAudio", "Create chord events from audio"},
			{"chord.map", "Map to chord track"},
			{"chord.assignVoices", "Assign voices to notes"},
			{"chordPads.set", "Change chord pads"},
			{"chordPads.assign", "Assign chords to pads"},
			{"chordPads.modify", chordpads::g_modifyAction},
			{"chordPads.setPad", "Change chord pad"},
			{"chordPads.move", "Move chord pad"},
			{"chordPads.fromChordTrack", "Assign pads from chord track"},
			{"chordPads.loadPreset", "Load chord pads preset"},
			{"chordPads.step", "Insert chord from pad"},
			{"chordPads.toTrack", "Chord pad to track"},
			{"chordPads.recordChord", "Record chord from pad"},
			{"chordPads.addPlayer", "Add chord pads player"},
			{"chordPads.setPattern", "Set chord pads pattern"},
			{"chordPads.setPlayer", "Change chord pads player"},
			{"chordPads.removePlayer", "Delete chord pads player"},
			{"automationLane.add", "Add automation lane"},
			{"automationLane.set", "Change automation lane"},
			{"automationLane.remove", "Remove automation lane"},
			{"automationPoint.add", "Add automation points"},
			{"automationPoint.set", "Change automation points"},
			{"automationPoint.remove", "Remove automation points"},
			{"automationPoint.duplicate", "Copy automation points"},
			{"automationPoint.cut", "Cut automation points"},
			{"automationPoint.paste", "Paste automation points"},
			{"automation.delete", "Delete automation"},
			{"automation.punchOut", "Punch out automation write"},
			{"automation.switchAll", "Switch automation of all tracks"},
			{"automation.writeInput", "Write controller automation"},
			{"automation.syncLaps", "Punch out automation write"},
			{"automation.release", "Punch out automation write"},
			{"automation.freezeTrim", "Freeze trim automation"},
			{"midiFile.import", "Import MIDI file"},
			{"audioFile.import", "Import audio files"},
			{"recording.add", "Record"},
			{"clip.set", "Change clip"},
			{"poolFolder.add", "Add pool folder"},
			{"poolFolder.set", "Change pool folder"},
			{"poolFolder.remove", "Remove pool folder"},
			{"pool.removeUnused", "Remove unused media"},
			{"media.removeMissing", "Remove missing files"},
		};

		// Empty for commands without a fixed name, such as transactions.
		std::string actionName(const std::string& command)
		{
			for (const ActionName& entry : g_actions)
				if (command == entry.command)
					return entry.action;
			return {};
		}

		// The current time in UTC, e.g. 2026-10-27T21:05:00Z.
		std::string now()
		{
			const std::time_t seconds = std::chrono::system_clock::to_time_t(std::chrono::system_clock::now());
			std::tm utc{};
#ifdef _WIN32
			gmtime_s(&utc, &seconds);
#else
			gmtime_r(&seconds, &utc);
#endif
			char text[32];
			std::strftime(text, sizeof text, "%Y-%m-%dT%H:%M:%SZ", &utc);
			return text;
		}

		// Announces undone or redone objects with the same events as the commands that change them; a track and
		// its channel come as separate track and channel events.
		template <typename T> Json objectJson(const Project& project, const T& value)
		{
			(void)project;
			return toJson(value);
		}
		inline Json objectJson(const Project& project, const Clip& clip)
		{
			return toJson(project, clip);
		}
		// The project's: a hosted instrument may have kept other settings than the step's (applyPlugins, history.cpp).
		inline Json objectJson(const Project& project, const Channel& channel)
		{
			return toJson(project.channels.at(channel.id));
		}
		template <typename T> void announceObjects(const Project& project, const std::vector<ObjectChange<T>>& changes,
			Direction direction, const std::string& kind, const char* key, CommandContext& context)
		{
			for (const ObjectChange<T>& change : changes)
			{
				const std::optional<T>& current = direction == Direction::Redo ? change.after : change.before;
				const std::optional<T>& previous = direction == Direction::Redo ? change.before : change.after;
				if (!current)
					context.emit(kind + ".removed", {{key, change.id}});
				else
					context.emit(kind + (previous ? ".changed" : ".added"), {{key, objectJson(project, *current)}});
			}
		}

		// Called after the change was applied to project in the given direction.
		void announce(const ProjectModel& model, const Project& project, const ProjectChange& change,
			Direction direction, CommandContext& context)
		{
			bool reordered = false;
			bool activated = false;
			if (change.settingsBefore && change.settingsAfter)
			{
				const bool redo = direction == Direction::Redo;
				const ProjectSettings& current = redo ? *change.settingsAfter : *change.settingsBefore;
				const ProjectSettings& previous = redo ? *change.settingsBefore : *change.settingsAfter;
				if (current.name != previous.name || current.sampleRate != previous.sampleRate ||
					current.tempo != previous.tempo || current.signatures != previous.signatures ||
					!(current.autoFades == previous.autoFades) || current.panLaw != previous.panLaw ||
					current.maxVolume != previous.maxVolume || !(current.colors == previous.colors) ||
					!(current.setup == previous.setup) || current.rootKey != previous.rootKey ||
					change.timeFormatBefore)
					context.emit("project.changed", projectSettingsJson(project));
				if (!(current.chordPads == previous.chordPads) || change.stepPositionBefore)
					context.emit("chordPads.changed", chordPadsJson(project));
				if (current.layered != previous.layered)
					context.emit("layered.changed", Json{{"layered", layeredJson(project)}});
				if (current.modulators != previous.modulators)
					context.emit("modulators.changed", Json{{"modulators", modulatorsJson(project)}});
				if (!(current.adm == previous.adm))
					context.emit("adm.changed", admStructureJson(project));
				// The arranger and transpose events are settings, so undo and redo announce them here, as the commands
				// that change them do (#896).
				if (!(current.arranger == previous.arranger))
					context.emit("arranger.changed", arrangerJson(project));
				if (!(current.transpose == previous.transpose))
					context.emit("transpose.changed", transposeJson(project));
				announceBusses(previous.busses, current.busses, context);
				announceCues(previous.cueMixes, current.cueMixes, context);
				reordered = current.tracks != previous.tracks;
				activated = current.activeMarkerTrack != previous.activeMarkerTrack;
			}
			else
			{
				if (change.timeFormatBefore)
					context.emit("project.changed", projectSettingsJson(project));
				if (change.stepPositionBefore)
					context.emit("chordPads.changed", chordPadsJson(project));
			}
			for (const ObjectChange<Track>& track : change.tracks)
				reordered = reordered || !track.before || !track.after || track.before->parent != track.after->parent ||
					track.before->children != track.after->children;
			announceObjects(project, change.tracks, direction, "track", "track", context);
			announceObjects(project, change.channels, direction, "channel", "channel", context);
			announceObjects(project, change.media, direction, "media", "media", context);
			announceObjects(project, change.poolFolders, direction, "poolFolder", "folder", context);
			announceObjects(project, change.clips, direction, "clip", "clip", context);
			announceObjects(project, change.audioParts, direction, "audioPart", "part", context);
			announceObjects(project, change.audioEvents, direction, "audioEvent", "event", context);
			announceObjects(project, change.markers, direction, "marker", "marker", context);
			announceObjects(project, change.linkGroups, direction, "linkGroup", "group", context);
			announceObjects(project, change.drumMaps, direction, "drumMap", "map", context);
			announceObjects(project, change.articulationMaps, direction, "articulationMap", "map", context);
			announceObjects(project, change.patterns, direction, "pattern", "pattern", context);
			// Slots as plugin.insert, plugin.remove and the other plugin.* commands announce them. Those of a channel
			// or bus that came or went are in its events.
			std::set<ObjectId> channels; // and busses, that came or went
			for (const ObjectChange<Channel>& channel : change.channels)
				if (!channel.before || !channel.after)
					channels.insert(channel.id);
			if (change.settingsBefore && change.settingsAfter)
			{
				const auto insertThoseNotIn = [&channels](
												  const std::vector<Bus>& busses, const std::vector<Bus>& others)
				{
					for (const Bus& bus : busses)
						if (std::none_of(
								others.begin(), others.end(), [&bus](const Bus& other) { return other.id == bus.id; }))
							channels.insert(bus.id);
				};
				insertThoseNotIn(change.settingsBefore->busses, change.settingsAfter->busses);
				insertThoseNotIn(change.settingsAfter->busses, change.settingsBefore->busses);
			}
			for (const ObjectChange<Slot>& slot : change.slots)
			{
				const std::optional<Slot>& current = direction == Direction::Redo ? slot.after : slot.before;
				const std::optional<Slot>& previous = direction == Direction::Redo ? slot.before : slot.after;
				if (channels.count((current ? current : previous)->channel) != 0)
					continue;
				if (!current)
					context.emit("plugin.removed", {{"slot", slot.id}});
				else
					context.emit(
						previous ? "plugin.changed" : "plugin.added", {{"slot", model.describeSlot(project, slot.id)}});
			}
			// After the tracks, so that a client knows the track that becomes active.
			if (activated)
				context.emit("marker.trackActivated", {{"track", project.activeMarkerTrack}});
			for (const MidiPartChange& part : change.midiParts)
			{
				const auto current = project.midiParts.find(part.id);
				const bool existed = direction == Direction::Redo ? part.before.has_value() : part.after.has_value();
				if (current == project.midiParts.end())
					context.emit("midiPart.removed", {{"part", part.id}});
				else
					context.emit(existed ? "midiPart.changed" : "midiPart.added", {{"part", toJson(current->second)}});
			}
			for (const AutomationLaneChange& lane : change.automation)
			{
				const auto current = project.automation.find(lane.id);
				const bool existed = direction == Direction::Redo ? lane.before.has_value() : lane.after.has_value();
				if (current == project.automation.end())
					context.emit("automationLane.removed", {{"lane", lane.id}});
				else
					context.emit(existed ? "automationLane.changed" : "automationLane.added",
						{{"lane", toJson(current->second)}});
			}
			if (reordered)
				context.emit("track.reordered", {{"tracks", project.trackOrder()}});
		}
	}

	// The write modes (#122): a parameter change on a write-enabled lane while playback runs is written as a point
	// of the lane's write pass at the project cursor (reference manual p. 871). The pass starts where the control is
	// first touched, replaces the lane's points from there on as it writes them, and ends at a punch out: the
	// control released in Touch mode, Write clicked off or the lane's writing suspended, playback stopped, located,
	// forwarded or rewound (transportCommandRan), the right locator reached in cycle mode (a lap of transport.get
	// since the pass's last write), or in Cross-Over mode when the value crosses the previous curve. After a jump
	// the lane is blocked until the control is released (channel.set's or parameter.set's released) or playback
	// stops, unless Continue Writing on Transport Jump is on (p. 894).

	bool ProjectModel::writesAutomation(const Project& project) const
	{
		return !m_automationPasses.empty() ||
			std::any_of(project.automation.begin(), project.automation.end(),
				[](const auto& lane) { return lane.second.write; }) ||
			std::any_of(project.trackById.begin(), project.trackById.end(),
				[](const auto& track) { return track.second.writeAutomation; }) ||
			std::any_of(
				project.busses.begin(), project.busses.end(), [](const Bus& bus) { return bus.writeAutomation; });
	}

	void ProjectModel::writeChangedChannelAutomation(
		Project& project, CommandContext& context, const Json& parameters, const Channel& before)
	{
		const ObjectId channelId = parameters.at("channel").get<ObjectId>();
		const auto channel = project.channels.find(channelId);
		if (channel == project.channels.end())
			return;
		const auto track = project.trackById.find(channel->second.track);
		if (track == project.trackById.end())
			return;
		const Json transport = context.call("transport.get");
		const Channel& after = channel->second;
		const auto write = [&](const AutomationTarget& target, double old, double value)
		{
			AutomationWrite change;
			change.before = old;
			writeAutomationPoint(project, context, track->first, target, value, transport, change);
		};
		const std::tuple<const char*, AutomationTargetType, double Channel::*> values[] = {
			{"volume", AutomationTargetType::Volume, &Channel::volume},
			{"pan", AutomationTargetType::Pan, &Channel::pan},
			{"panLeft", AutomationTargetType::PanLeft, &Channel::panLeft},
			{"panRight", AutomationTargetType::PanRight, &Channel::panRight}};
		for (const auto& [key, type, member] : values)
			if (parameters.contains(key))
				write({type, 0, 0, 0, 0}, before.*member, after.*member);
		if (parameters.contains("mute"))
			write({AutomationTargetType::Mute, 0, 0, 0, 0}, before.mute ? 1.0 : 0.0, after.mute ? 1.0 : 0.0);
		if (parameters.contains("sends"))
			for (const Json& send : parameters.at("sends"))
				for (const auto& [key, type] :
					{std::pair{"level", AutomationTargetType::SendLevel}, std::pair{"on", AutomationTargetType::SendOn},
						std::pair{"preFader", AutomationTargetType::SendPreFader}})
					if (send.contains(key))
					{
						const auto number = send.at("send").get<uint8_t>();
						const auto valueOf = [type = type](const Send& value)
						{
							if (type == AutomationTargetType::SendOn)
								return value.on ? 1.0 : 0.0;
							if (type == AutomationTargetType::SendPreFader)
								return value.preFader ? 1.0 : 0.0;
							return value.level;
						};
						write({type, 0, number, 0, 0}, valueOf(before.sends[number - 1]),
							valueOf(after.sends[number - 1]));
					}
		writeChangedSections(project, context, track->first, before.sections, after.sections, transport);
	}

	void ProjectModel::writeChangedSections(Project& project, CommandContext& context, ObjectId owner,
		const ChannelSections& before, const ChannelSections& after, const Json& transport)
	{
		const Json& parameters = context.parameters();
		if (!(parameters.contains("pre") || parameters.contains("eq") || parameters.contains("strip") ||
				parameters.contains("surround")))
			return;
		// The parameters that the command names come out the same whatever they were.
		ChannelSections low;
		ChannelSections high;
		for (const processors::ParameterInfo& info : stripParameters())
		{
			setStripValue(low, info.id, info.minimum);
			setStripValue(high, info.id, info.maximum);
		}
		low = sectionsFromJson(parameters, low);
		high = sectionsFromJson(parameters, high);
		const auto at = transport.at("position").get<int64_t>();
		for (const processors::ParameterInfo& info : stripParameters())
		{
			const AutomationTarget target{AutomationTargetType::Strip, info.id, 0, 0, 0};
			const double value = stripValue(after, info.id);
			AutomationWrite write;
			write.before = stripValue(before, info.id);
			bool changed = value != *write.before;
			// Set to the static value that it has while its lane plays another one: a change of what plays.
			if (!changed && stripValue(low, info.id) == stripValue(high, info.id))
				if (const std::optional<double> played = playedValue(owner, target, at))
					changed = std::abs(*played - value) > 1e-6; // a gain comes back from a linear one
			if (changed)
				writeAutomationPoint(project, context, owner, target, value, transport, write);
		}
	}

	void ProjectModel::writeDirectRouteSwitches(Project& project, CommandContext& context,
		const std::map<ObjectId, uint8_t>& actives, uint8_t named, uint8_t on)
	{
		if (actives.empty() || !writesAutomation(project))
			return;
		// The channels the switch goes on to, as channel.set and parameter.set pass it on.
		const Json& parameters = context.parameters();
		const ObjectId source = parameters.at("channel").get<ObjectId>();
		std::vector<ObjectId> targets = linkedTo(project, source, "routing", parameters.value("linked", true),
			parameters.value("quickLink", std::vector<ObjectId>{}));
		targets.insert(targets.begin(), source);
		const Json transport = context.call("transport.get");
		for (const ObjectId id : targets)
		{
			const Channel& after = project.channels.at(id);
			if (after.format == ChannelFormat::None || project.trackById.count(after.track) == 0)
				continue;
			uint8_t configured = 0;
			for (size_t slot = 0; slot < g_maxDirectRoutes; ++slot)
				if ((slot == 0 ? after.output : after.directRouting.destinations[slot - 1]) != 0)
					configured |= static_cast<uint8_t>(1u << slot);
			if (id != source && (on & ~configured) != 0)
				continue; // a channel without the destination of a slot to switch on can't take the switch
			// The stored slots aren't what plays while the lanes do: without Summing Mode every configured slot is
			// written, so that no other lane keeps playing beside the chosen one.
			writeRouteSwitches(project, context, after.track,
				{actives.at(id), after.directRouting.actives, configured, named, after.directRouting.summing},
				transport);
		}
	}

	void ProjectModel::writeRouteSwitches(
		Project& project, CommandContext& context, ObjectId owner, const RouteSwitches& switches, const Json& transport)
	{
		auto written =
			static_cast<uint8_t>((switches.before ^ switches.after) | (switches.named & switches.configured));
		if (written != 0 && !switches.summing)
			written |= switches.configured;
		for (size_t slot = 0; slot < g_maxDirectRoutes; ++slot)
			if (((written >> slot) & 1) != 0)
			{
				AutomationWrite write;
				write.held = false; // a click holds nothing, so a jump ends the pass instead of blocking it
				write.before = (switches.before >> slot) & 1;
				writeAutomationPoint(project, context, owner,
					{AutomationTargetType::DirectRoute, 0, static_cast<uint8_t>(slot + 1), 0, 0},
					(switches.after >> slot) & 1, transport, write);
			}
	}

	bool ProjectModel::writeControllerAutomation(Project& project, CommandContext& context, const Json& transport)
	{
		if (!m_controllerAutomationInput)
			return false;
		const std::vector<ControllerAutomationInput> inputs = m_controllerAutomationInput();
		bool wrote = false;
		for (const ControllerAutomationInput& input : inputs)
		{
			const auto track = project.trackById.find(input.track);
			if (track == project.trackById.end() || !track->second.writeAutomation ||
				project.ccAutomation.recordDestination(input.controller) != CcRecordDestination::AutomationTrack)
				continue;
			AutomationTarget target;
			target.type = AutomationTargetType::Controller;
			target.number = input.controller;
			target.channel = input.channel;
			AutomationWrite write;
			TransportStamp& stamp = write.stamp.emplace();
			stamp.playing = true; // recordedAt kept only frames that played
			stamp.position = input.position;
			stamp.lap = input.lap;
			stamp.arrangerJumps = input.arrangerJumps;
			stamp.locates = input.locates;
			stamp.lapFrom = input.lapFrom;
			stamp.arrangerJumpFrom = input.arrangerJumpFrom;
			write.held = false; // controller input has no release, so a jump ends its pass instead of blocking it
			wrote =
				writeAutomationPoint(project, context, track->first, target, input.value, transport, write) || wrote;
		}
		return wrote;
	}

	namespace
	{
		// The channel that hosts a plugin instrument, whose slot has the channel's id (#73); null if it doesn't.
		const Channel* hostedInstrumentChannel(const Project& project, ObjectId id)
		{
			const auto found = project.channels.find(id);
			if (found == project.channels.end() || found->second.instrument.empty() ||
				processors::findBuiltin(found->second.instrument) != nullptr || !isPluginId(found->second.instrument))
				return nullptr;
			const auto track = project.trackById.find(found->second.track);
			return track != project.trackById.end() && hostsInstrument(track->second.type) ? &found->second : nullptr;
		}
	}

	std::optional<bool> ProjectModel::applyPluginChanges(
		Project& project, CommandContext& context, const Json& parameters, const Json& transport)
	{
		const ObjectId slot = parameters.at("slot").get<ObjectId>();
		const auto apply = [&](const Json& each)
		{
			return applyParameterChanges(
				project, context, slot, each.at("parameter").get<uint32_t>(), each.at("changes"), transport);
		};
		std::optional<bool> wrote = apply(parameters);
		if (const auto more = parameters.find("more"); more != parameters.end())
			for (const Json& each : *more)
				if (const std::optional<bool> outcome = apply(each))
					wrote = *outcome || wrote.value_or(false);
		return wrote;
	}

	std::optional<bool> ProjectModel::applyParameterChanges(Project& project, CommandContext& context, ObjectId slotId,
		uint32_t parameter, const Json& changes, const Json& transport)
	{
		const auto slot = project.slots.find(slotId);
		const Channel* const hosted = slot == project.slots.end() ? hostedInstrumentChannel(project, slotId) : nullptr;
		if (slot == project.slots.end() && hosted == nullptr)
			return std::nullopt; // the slot went before the posted changes ran
		const ObjectId owner = hosted != nullptr ? hosted->id : slot->second.channel;
		const auto channel = project.channels.find(owner);
		if (channel == project.channels.end() && !isBus(project, owner))
			return std::nullopt;
		const bool onChannel = channel != project.channels.end();
		const ObjectId laneOwner = onChannel ? channel->second.track : owner;
		// The lane's target: a hosted instrument's parameters are its track's instrument ones.
		const AutomationTarget target{
			hosted != nullptr ? AutomationTargetType::Instrument : AutomationTargetType::Plugin, parameter, 0, 0,
			hosted != nullptr ? 0 : slotId};
		// Only a parameter the document lists can be automated: a read-only one such as a meter, a hidden one, or one
		// the plugin hasn't reported. A plugin may change those itself; the write skips them.
		const auto listed = [&project, &slot, &target, slotId, hosted]()
		{
			if (hosted == nullptr)
				if (const processors::BuiltinInfo* info = processors::findBuiltinPlugin(slot->second.plugin))
					if (processors::findParameter(*info, target.parameter) != nullptr)
						return true;
			const auto reported = project.pluginParameters.find(slotId);
			if (reported == project.pluginParameters.end())
				return false;
			return std::any_of(reported->second.begin(), reported->second.end(), [&target](const PluginParameter& each)
				{ return each.id == target.parameter && each.automatable && !each.hidden && !each.readOnly; });
		};
		if (!listed())
			return std::nullopt;
		// The values text and the static values follow the plugin, as its own changes reach it. They are no part of the
		// undo step.
		context.ignorePluginParameters();
		std::optional<double> before; // the value before the changes, which a slot's write keeps
		if (const auto reported = project.pluginParameters.find(slotId);
			hosted == nullptr && reported != project.pluginParameters.end())
			for (const PluginParameter& each : reported->second)
				if (each.id == target.parameter)
				{
					const auto set = slot->second.parameters.find(target.parameter);
					before = each.fromPlugin || set == slot->second.parameters.end() ? each.value : set->second;
				}
		std::optional<double> changedValue;
		const auto last = std::find_if(
			changes.rbegin(), changes.rend(), [](const Json& change) { return change.at("kind") == "value"; });
		if (auto reported = project.pluginParameters.find(slotId);
			last != changes.rend() && reported != project.pluginParameters.end())
		{
			const double value = last->at("value").get<double>();
			for (PluginParameter& each : reported->second)
				if (each.id == target.parameter)
				{
					if (each.value != value || !each.fromPlugin)
						changedValue = value;
					each.value = value;
					each.fromPlugin = true; // the plugin's own change: don't send it back
				}
		}
		if (hosted != nullptr && changedValue)
			context.emit("instrument.parametersChanged",
				{{"channel", owner}, {"metadata", false},
					{"values", {{{"parameter", target.parameter}, {"value", *changedValue}}}}});
		bool wrote = false;
		for (const Json& change : changes)
		{
			// A change the plugin marked DontRecord, e.g. a mapped controller or a value its processor reported,
			// updates the document's value above but the host mustn't record it as automation.
			if (!change.value("record", true))
				continue;
			AutomationWrite write;
			TransportStamp& stamp = write.stamp.emplace();
			stamp.playing = change.value("playing", true);
			stamp.position = change.value("position", int64_t{-1});
			stamp.lap = change.value("lap", uint64_t{0});
			stamp.arrangerJumps = change.value("arrangerJumps", uint64_t{0});
			stamp.locates = change.value("locates", uint64_t{0});
			stamp.lapFrom = change.value("lapFrom", int64_t{-1});
			stamp.arrangerJumpFrom = change.value("arrangerJumpFrom", int64_t{-1});
			const std::string kind = change.at("kind").get<std::string>();
			const bool stale = isStaleStamp(stamp, transport);
			// A gesture's end always releases the lane: one queued before a locate and delivered after it ends the
			// gesture as of now, where the locate ended the pass, not at the end's old sample (#2541).
			if (kind == "end")
			{
				releaseAutomationLane(project, context, laneOwner, target, stale ? nullptr : &write);
				continue;
			}
			// A begin writes nothing, so its stamp doesn't matter. A flush of a plugin that is off has none.
			if (kind == "begin")
			{
				touchParameter(project, owner, toJson(target), context);
				continue;
			}
			// A change queued before a locate that reaches the writer after it belongs to the playback before the
			// locate: writing it would open or extend a pass at its old position and erase the lane's points there
			// (#2541).
			if (stale)
				continue;
			// A value inside a gesture is a touch that stays held until the gesture's end; one without a gesture is
			// no held control.
			write.held = change.value("gesture", uint64_t{0}) != 0;
			write.before = before;
			write.announce = false;
			wrote = writeAutomationPoint(
						project, context, laneOwner, target, change.at("value").get<double>(), transport, write) ||
				wrote;
		}
		if (const AutomationLane* lane = wrote ? laneOf(project, laneOwner, target) : nullptr)
			context.emit("automationLane.changed", {{"lane", toJson(*lane)}});
		return wrote;
	}

	bool ProjectModel::flushPluginChanges(Project& project, CommandContext& context, const Json& transport)
	{
		if (!m_pluginChangesInput)
			return false;
		bool wrote = false;
		for (const Json& parameters : m_pluginChangesInput())
			wrote = applyPluginChanges(project, context, parameters, transport).value_or(false) || wrote;
		return wrote;
	}

	void ProjectModel::releaseChangedChannelAutomation(
		Project& project, CommandContext& context, const Json& parameters)
	{
		if (m_automationPasses.empty() && m_pendingFaderWrites.empty())
			return;
		const ObjectId channelId = parameters.at("channel").get<ObjectId>();
		const auto channel = project.channels.find(channelId);
		if (channel == project.channels.end())
			return;
		const auto track = project.trackById.find(channel->second.track);
		if (track == project.trackById.end())
			return;
		bool any = false;
		const std::pair<const char*, AutomationTargetType> targets[] = {{"volume", AutomationTargetType::Volume},
			{"pan", AutomationTargetType::Pan}, {"panLeft", AutomationTargetType::PanLeft},
			{"panRight", AutomationTargetType::PanRight}, {"mute", AutomationTargetType::Mute}};
		for (const auto& [key, type] : targets)
			if (parameters.contains(key))
			{
				any = true;
				AutomationTarget target;
				target.type = type;
				releaseAutomationLane(project, context, track->first, target);
			}
		if (parameters.contains("sends"))
			for (const Json& send : parameters.at("sends"))
				for (const auto& [key, type] :
					{std::pair{"level", AutomationTargetType::SendLevel}, std::pair{"on", AutomationTargetType::SendOn},
						std::pair{"preFader", AutomationTargetType::SendPreFader}})
					if (send.contains(key))
					{
						any = true;
						const auto number = send.at("send").get<uint8_t>();
						releaseAutomationLane(project, context, track->first, {type, 0, number, 0, 0});
					}
		// The pre, eq, strip and surround keys release the lanes of their sections' parameters; named, they are
		// controls even without lanes, so they never release every control of the channel; nor do sends without these.
		any = any || parameters.contains("sends") || parameters.contains("pre") || parameters.contains("eq") ||
			parameters.contains("strip") || parameters.contains("surround") ||
			parameters.contains("directRouting"); // its switches are never held
		for (const auto& [id, lane] : project.automation)
			if (lane.track == track->first && lane.target.type == AutomationTargetType::Strip &&
				parameters.contains(stripKey(lane.target.parameter)))
				releaseAutomationLane(project, context, track->first, lane.target);
		if (!any) // no parameter named: every control of the channel was released
			for (const auto& [id, lane] : project.automation)
				if (lane.track == track->first)
					releaseAutomationLane(project, context, track->first, lane.target);
	}

	void ProjectModel::writeChangedBusAutomation(Project& project, CommandContext& context, const Json& parameters,
		const Bus& before, const ChannelSections& sections, uint8_t actives)
	{
		if (!writesAutomation(project))
			return;
		const ObjectId id = parameters.at("bus").get<ObjectId>();
		const Json transport = context.call("transport.get");
		if (parameters.contains("volume"))
		{
			AutomationWrite write;
			write.held = parameters.value("held", true);
			write.before = before.volume;
			writeAutomationPoint(project, context, id, {AutomationTargetType::Volume, 0, 0, 0, 0},
				findBus(project, id).volume, transport, write);
		}
		writeChangedSections(project, context, id, sections, findBus(project, id).sections, transport);
		if (!parameters.contains("directRouting"))
			return;
		// Its direct routing switches, as a channel's (writeDirectRouteSwitches).
		const HardwareRouting& routing = findBus(project, id).directRouting;
		uint8_t configured = 1; // slot 1 has the bus's own ports
		for (size_t slot = 1; slot < g_maxDirectRoutes; ++slot)
			if (!routing.destinations[slot - 1].ports.empty())
				configured |= static_cast<uint8_t>(1u << slot);
		writeRouteSwitches(project, context, id,
			{actives, routing.actives, configured, switchedRoutes(parameters.at("directRouting")).named,
				routing.summing},
			transport);
	}

	void ProjectModel::releaseChangedBusAutomation(Project& project, CommandContext& context, const Json& parameters)
	{
		if (m_automationPasses.empty())
			return;
		const ObjectId id = parameters.at("bus").get<ObjectId>();
		for (const auto& [laneId, lane] : project.automation)
			if (lane.bus == id &&
				(lane.target.type == AutomationTargetType::Volume
						? parameters.contains("volume")
						: parameters.contains(stripKey(lane.target.parameter))))
				releaseAutomationLane(project, context, id, lane.target);
	}

	void ProjectModel::releaseAutomationLane(Project& project, CommandContext& context, ObjectId trackId,
		const AutomationTarget& target, const AutomationWrite* write)
	{
		AutomationLane* lane = laneOf(project, trackId, target);
		if (lane == nullptr)
			return;
		Json transport;
		FaderWritePosition at;
		if (write == nullptr && target.type == AutomationTargetType::Volume)
		{
			transport = context.call("transport.get");
			at = faderWritePosition(project, trackId, transport);
			if (at.delay != 0)
				endLappedPasses(project, context, transport, lane->id);
		}
		const AutomationWriteMode mode = writeModeOf(project, *lane, m_automationSettings.writeMode);
		if (const auto pending = m_pendingFaderWrites.find(lane->id); pending != m_pendingFaderWrites.end())
		{
			if (mode == AutomationWriteMode::Touch || !pending->second.resume)
				m_pendingFaderWrites.erase(pending);
			else
				pending->second.write.held = false;
		}
		const auto pass = m_automationPasses.find(lane->id);
		if (pass == m_automationPasses.end())
			return;
		if (pass->second.active)
		{
			// In touch mode the release is the punch out (p. 885), where the control was let go: a queued gesture's
			// end carries its sample (#70). In latch and cross-over mode a release must not punch the pass out, so the
			// pass goes on, but its control is no longer held: a jump from here blocks only passes whose control is
			// held (p. 894).
			if (mode == AutomationWriteMode::Touch)
			{
				if (transport.is_null())
					transport = context.call("transport.get");
				if (at.position >= 0)
					transport["position"] = at.position;
				punchOutLane(project, context, *lane, pass->second, transport, false, write);
			}
			else
			{
				pass->second.held = false;
			}
		}
		else if (pass->second.blocked)
		{
			m_automationPasses.erase(pass); // the control is no longer held across the jump
		}
	}

	bool ProjectModel::isStaleStamp(const TransportStamp& stamp, const Json& transport)
	{
		return stamp.locates < transport.value("locates", uint64_t{0});
	}

	FaderWritePosition ProjectModel::faderWritePosition(
		const Project& project, ObjectId owner, const Json& transport) const
	{
		if (!m_faderWritePosition)
			return {};
		const auto track = project.trackById.find(owner);
		return m_faderWritePosition(track != project.trackById.end() ? track->second.channel : owner, transport);
	}

	void ProjectModel::deferFaderWrite(
		ObjectId lane, double value, const Json& transport, const AutomationWrite& write, bool resume)
	{
		PendingFaderWrite& pending = m_pendingFaderWrites[lane];
		pending.stamp = {true, -1, transport.at("laps").get<uint64_t>(), transport.at("arrangerJumps").get<uint64_t>(),
			transport.at("locates").get<uint64_t>()};
		pending.write = write;
		pending.value = value;
		pending.resume = resume;
		m_waitsForFaderWrites = true;
	}

	bool ProjectModel::resumeFaderWrites(Project& project, CommandContext& context, const Json& transport)
	{
		bool wrote = false;
		for (auto it = m_pendingFaderWrites.begin(); it != m_pendingFaderWrites.end();)
		{
			PendingFaderWrite& pending = it->second;
			const auto lane = project.automation.find(it->first);
			const bool playing = transport.at("playing").get<bool>();
			const bool sameRun = playing && !isStaleStamp(pending.stamp, transport) &&
				pending.stamp.lap == transport.at("laps").get<uint64_t>() &&
				pending.stamp.arrangerJumps == transport.at("arrangerJumps").get<uint64_t>();
			if (sameRun && lane != project.automation.end())
			{
				const ObjectId owner = lane->second.bus != 0 ? lane->second.bus : lane->second.track;
				const FaderWritePosition at = faderWritePosition(project, owner, transport);
				if (at.delay != 0 && at.position < 0)
				{
					++it;
					continue;
				}
				if (pending.resume)
				{
					pending.stamp.position = at.delay != 0 ? at.start : transport.at("position").get<int64_t>();
					pending.write.stamp = pending.stamp;
					wrote = writeAutomationPoint(project, context, owner, lane->second.target, pending.value, transport,
								pending.write) ||
						wrote;
				}
			}
			it = m_pendingFaderWrites.erase(it);
		}
		m_waitsForFaderWrites = !m_pendingFaderWrites.empty();
		return wrote;
	}

	void ProjectModel::punchOutJumpedFader(Project& project, CommandContext& context, AutomationLane& lane,
		const Json& where, const Json& destination, bool resumes)
	{
		AutomationPass& pass = m_automationPasses.at(lane.id);
		const bool held = pass.held;
		const double last = pass.lastValue;
		punchOutLane(project, context, lane, pass, where, held && resumes, nullptr, true);
		if (held && resumes)
			deferFaderWrite(lane.id, last, destination, {}, true);
	}

	bool ProjectModel::writeAutomationPoint(Project& project, CommandContext& context, ObjectId trackId,
		const AutomationTarget& target, double value, const Json& transport, const AutomationWrite& write)
	{
		// Suspend Write (pp. 892-893) keeps the parameter's group out of every pass, also of lanes not there yet.
		if (project.automationSettings.suspendWrite.count(automationGroup(target)) != 0)
			return false;
		AutomationLane* lane = laneOf(project, trackId, target);
		// trackId is a bus when no track has it (#2339); a bus has the default track's musical time base.
		const bool onBus = project.trackById.count(trackId) == 0;
		static const Track busTrack;
		const Track& track = onBus ? busTrack : project.trackById.at(trackId);
		const bool writesAll = onBus ? busWrites(project, trackId) : track.writeAutomation;
		const bool trimMode = !onBus && inTrimMode(track);
		// A queued write carries what playback had when it happened; a later state mustn't judge it (#70).
		const TransportStamp* stamp = write.stamp ? &*write.stamp : nullptr;
		if (stamp != nullptr && isStaleStamp(*stamp, transport))
			return false; // from before a locate, delivered after it: don't open or extend a pass (#2541)
		// An arranger turn before the write stays in its stamp: the pass punches out there and the write is placed.
		const bool playing = stamp != nullptr ? stamp->playing : transport.at("playing").get<bool>();
		// A write-enabled track writes every parameter of its channel, and one without a lane gets one, which reads
		// (reference manual pp. 870-871); trim mode changes only existing curves, so it adds no volume lane. What
		// can't be automated, such as a VCA fader's mute, gets none.
		if (lane == nullptr && writesAll && playing && (!trimMode || target.type != AutomationTargetType::Volume) &&
			canAutomate(project, trackId, target))
		{
			AutomationLane added;
			added.id = project.newId();
			(onBus ? added.bus : added.track) = trackId;
			added.target = target;
			lane = &(project.automation[added.id] = std::move(added));
			context.emit("automationLane.added", {{"lane", toJson(*lane)}});
		}
		if (lane == nullptr || !(lane->write || writesAll) || lane->suspendWrite)
			return false;
		FaderWritePosition fader;
		if (playing && stamp == nullptr && target.type == AutomationTargetType::Volume)
		{
			fader = faderWritePosition(project, trackId, transport);
			if (fader.delay != 0)
			{
				endLappedPasses(project, context, transport, lane->id);
				if (fader.position < 0)
				{
					const auto pass = m_automationPasses.find(lane->id);
					const bool blocked = pass != m_automationPasses.end() && pass->second.blocked;
					deferFaderWrite(lane->id, value, transport, write, !blocked);
					return false;
				}
				if (!m_pendingFaderWrites.empty())
					resumeFaderWrites(project, context, transport);
			}
		}
		const int64_t sample = stamp != nullptr ? stamp->position : fader.position;
		const int64_t at = sample >= 0
			? time::rebase({time::TimeBase::Linear, sample}, track.timeBase, project.tempo, project.sampleRate).value
			: cursorInBase(project, track, transport);
		// The cycle jumped or the arranger chain turned since the pass's last write: playback jumped, where the pass
		// punched out (reference manual pp. 885, 894). Unless Continue Writing on Transport Jump is on, a lane whose
		// control is still held writes nothing more until the control is released (p. 894); with it, or with the
		// control released before the jump, this write starts a pass where playback went. A queued write carries the
		// lap and arranger turns of when it happened.
		const auto laps = stamp != nullptr ? stamp->lap : transport.at("laps").get<uint64_t>();
		const auto arrangerJumps =
			stamp != nullptr ? stamp->arrangerJumps : transport.at("arrangerJumps").get<uint64_t>();
		if (const auto running = m_automationPasses.find(lane->id); playing && running != m_automationPasses.end() &&
			running->second.active && (running->second.lap != laps || running->second.arrangerJumps != arrangerJumps))
		{
			const bool held = running->second.held; // the control's state across the jump
			punchOutLane(
				project, context, *lane, running->second, transport, false, stamp != nullptr ? &write : nullptr);
			if (!project.automationSettings.continueOnTransportJump && held)
			{
				m_automationPasses[lane->id].blocked = true;
				return true; // the punch out changed the lane
			}
		}
		AutomationPass& pass = m_automationPasses[lane->id];
		if (pass.blocked)
			return false;
		if (!playing)
		{
			// Playback stopped: a running pass punches out (reference manual p. 885).
			if (!pass.active)
				return false;
			punchOutLane(project, context, *lane, pass, transport, false, stamp != nullptr ? &write : nullptr);
			return true;
		}
		pass.held = write.held; // a parameter write is a touch: the control is held; controller input isn't
		// Trim mode (p. 888) writes the change to the curve of a previous pass, on volume lanes. It changes only
		// existing automation: where the lane has no curve, or a gap, nothing is written.
		const bool trims = pass.active ? pass.trim : trimMode && lane->target.type == AutomationTargetType::Volume;
		const std::pair<double, double> range = automationRange(project, *lane);
		// The first write on a lane without points: the lane plays its first point's value before it, so the value
		// before the write gets a point at the project's start, the initial value (reference manual pp. 872, 881).
		bool first = false;
		if (!pass.active && !trims && write.before && lane->points.empty() && !project.virginTerritory && at > 0)
		{
			first = true;
			AutomationPoint start;
			start.id = project.newId();
			start.position = {track.timeBase, 0};
			start.value = std::clamp(*write.before, range.first, range.second);
			start.shape = AutomationShape::Step;
			lane->points[start.id] = start;
		}
		const std::optional<double> original = curveValueAt(project, pass.active ? pass.before : lane->points, at);
		if (trims && !original)
			return false;
		if (!pass.active)
		{
			// The pass starts where the control is first touched: the lane's points from there on are replaced as
			// the pass writes them ("if you draw over existing events, a new curve is created", p. 872).
			pass.active = true;
			pass.first = first;
			pass.before = lane->points;
			pass.punchIn = at;
			pass.lastAt = -1; // nothing written yet: the cross-over check starts from the second write
			if (original)
				pass.lastValue = *original;
			pass.trim = trims;
			pass.trimBefore = lane->trim;
			pass.trimCurve = lane->trim;
			pass.lastTrim = 0.0;
			// In trim mode the pass replaces the trim curve from there on, and leaves the points as they are.
			std::map<ObjectId, AutomationPoint>& replaced = trims ? pass.trimCurve : lane->points;
			for (auto it = replaced.begin(); it != replaced.end();)
			{
				if (it->second.position.value >= at)
					it = replaced.erase(it);
				else
					++it;
			}
		}
		// The point at the cursor; one at the same position is replaced, the last one at a position being the value
		// from there on.
		const std::optional<processors::ParameterInfo> parameter = automatedParameter(project, *lane);
		const bool stepped = isSwitchAutomation(lane->target.type) || (parameter && parameter->stepped);
		double written = std::clamp(value, range.first, range.second);
		if (parameter && parameter->stepped)
			written =
				dsp::clampParameterStep(written, range.first, range.second, parameter->stepCount, parameter->stepped);
		else if (stepped)
			written = std::round(written);
		// In trim mode the point goes to the trim curve: the change from the previous curve there.
		std::map<ObjectId, AutomationPoint>& curve = pass.trim ? pass.trimCurve : lane->points;
		for (auto it = curve.begin(); it != curve.end();)
		{
			if (it->second.position.value == at)
				it = curve.erase(it);
			else
				++it;
		}
		AutomationPoint point;
		point.id = project.newId();
		point.position = {track.timeBase, at};
		point.value = pass.trim ? written - original.value_or(written) : written;
		point.shape = stepped ? AutomationShape::Step : AutomationShape::Linear;
		curve[point.id] = point;
		// The value the lane played there before: in trim mode the curve trimmed by the trim curve the pass started
		// with.
		const std::optional<double> previous = original
			? std::optional<double>{pass.trim ? *original + trimValueAt(pass.trimBefore, at) : *original}
			: std::nullopt;
		pass.delta = previous && !pass.first ? std::optional<double>{written - *previous} : std::nullopt;
		if (pass.trim)
		{
			pass.lastTrim = point.value;
			writeTrim(project, *lane, pass.before, pass.trimCurve);
		}
		// Cross-Over: the pass ends as soon as a re-touched control crosses the previous curve (p. 887). The first
		// write of a pass never crosses it. On/off switches like the mute always latch, whatever the write mode.
		const AutomationWriteMode mode = writeModeOf(project, *lane, m_automationSettings.writeMode);
		bool crossed = false;
		if (mode == AutomationWriteMode::Crossover && pass.lastAt >= 0 && pass.lastAt < at && previous)
		{
			crossed = written != pass.lastValue &&
				((pass.lastValue - *previous) * (written - *previous) < 0.0 || written == *previous);
		}
		pass.lastAt = at;
		pass.lastValue = written;
		pass.lap = laps;
		pass.arrangerJumps = arrangerJumps;
		if (write.announce)
			context.emit("automationLane.changed", {{"lane", toJson(*lane)}});
		if (crossed)
		{
			Json where = transport;
			if (fader.position >= 0)
				where["position"] = fader.position;
			punchOutLane(project, context, *lane, pass, where);
		}
		else if (stamp != nullptr && stamp->playing && !transport.at("playing").get<bool>())
		{
			// A queued write that played but is applied after playback stopped belongs to the pass that stop ended:
			// end it here, so it can't run on into a later playback and replace the lane's points in between (#70).
			punchOutLane(project, context, *lane, pass, transport, false, &write);
		}
		return true;
	}

	void ProjectModel::punchOutLane(Project& project, CommandContext& context, AutomationLane& lane,
		AutomationPass& pass, const Json& transport, bool held, const AutomationWrite* write, bool keepLast)
	{
		if (!pass.active)
			return;
		pass.active = false;
		const time::TimeBase base = automationTimeBase(project, lane);
		const auto inBase = [&](int64_t samples)
		{ return time::rebase({time::TimeBase::Linear, samples}, base, project.tempo, project.sampleRate).value; };
		// Where the pass punches out: at the cursor, at the right locator if the cycle jumped since the pass's last
		// write, or where the arranger's turn jumped from if the chain turned since (as it punches out where playback
		// was, reference manual pp. 885, 894). A queued write carries the position, the lap and the arranger turns it
		// happened with, so a later transport state doesn't move its punch out (#70).
		const TransportStamp* stamp = write != nullptr && write->stamp ? &*write->stamp : nullptr;
		int64_t linear =
			stamp != nullptr && stamp->position >= 0 ? stamp->position : transport.at("position").get<int64_t>();
		if (stamp != nullptr)
		{
			if (stamp->lap != pass.lap && stamp->lapFrom >= 0)
				linear = stamp->lapFrom;
			else if (stamp->arrangerJumps != pass.arrangerJumps && stamp->arrangerJumpFrom >= 0)
				linear = stamp->arrangerJumpFrom;
		}
		else if (transport.at("laps").get<uint64_t>() != pass.lap)
		{
			linear = transport.at("right").get<int64_t>();
		}
		else if (transport.at("arrangerJumps").get<uint64_t>() != pass.arrangerJumps)
		{
			linear = transport.at("arrangerJumpFrom").get<int64_t>();
		}
		const int64_t at = inBase(linear);
		{
			// The points the pass wrote lose their spikes and what the curve doesn't need (p. 894). The tolerance
			// is reductionLevel per mille of the range at 100 %, about 0.15 dB of volume: well below what is heard.
			// ponytail: the spike range is converted to the time base at the punch out; a tempo change inside the
			// range would need it per point.
			std::map<ObjectId, AutomationPoint>& curve = pass.trim ? pass.trimCurve : lane.points;
			std::vector<AutomationPoint> written;
			for (auto it = curve.begin(); it != curve.end();)
			{
				if (it->second.position.value >= pass.punchIn)
				{
					written.push_back(it->second);
					it = curve.erase(it);
				}
				else
				{
					++it;
				}
			}
			std::stable_sort(written.begin(), written.end(),
				[](const AutomationPoint& a, const AutomationPoint& b) { return a.position.value < b.position.value; });
			const auto range = automationRange(project, lane);
			removeSpikes(written,
				inBase(linear +
					std::llround(project.automationSettings.spikeDetectionRange * project.sampleRate / 1000.0)) -
					at);
			reducePoints(written,
				project.automationSettings.reductionLevel / 100.0 * 0.001 * (range.second - range.first),
				stepCurve(project, lane));
			for (const AutomationPoint& point : written)
				curve[point.id] = point;
		}
		// The lane's points past the punch out, which the pass had replaced, come back. A pass in trim mode ends
		// its trim curve instead, which goes back to the trim curve the pass started with (0 without one), whose
		// points past the punch out come back (p. 888).
		std::map<ObjectId, AutomationPoint>& curve = pass.trim ? pass.trimCurve : lane.points;
		for (const auto& [id, point] : pass.trim ? pass.trimBefore : pass.before)
			if (point.position.value > at)
				curve[id] = point;
		const double found = pass.trim ? pass.lastTrim : pass.lastValue;
		// Where the previous curve is a gap at the punch out, with virgin territory, the pass ends with a
		// terminator point, so that automation data is found only where a pass wrote it (reference manual p. 881).
		const std::optional<double> previous = pass.trim ? std::optional<double>{trimValueAt(pass.trimBefore, at)}
														 : curveValueAt(project, pass.before, at);
		const bool endsInGap = project.virginTerritory && !previous.has_value();
		const auto addPoint = [&](int64_t position, double value, AutomationShape shape, bool terminator)
		{
			AutomationPoint point;
			point.id = project.newId();
			point.position = {base, position};
			point.value = value;
			point.shape = shape;
			point.terminator = terminator;
			curve[point.id] = point;
		};
		const auto pointAt = [&](int64_t position, double value, AutomationShape shape, bool terminator)
		{
			for (auto it = curve.begin(); it != curve.end();)
			{
				if (it->second.position.value == position)
					it = curve.erase(it);
				else
					++it;
			}
			addPoint(position, value, shape, terminator);
		};
		// On/off switches like the mute always latch (p. 887). A held control or delayed fader jumping away also
		// keeps its last value through the punch out, so the end of the audio already on its way keeps that value.
		const AutomationWriteMode mode =
			held || keepLast ? AutomationWriteMode::Latch : writeModeOf(project, lane, m_automationSettings.writeMode);
		// The shape the previous curve (in trim mode the previous trim curve, 0 before its first point) goes on with
		// from a position: a point returning to it there keeps its steps.
		const auto previousShape = [&](int64_t position)
		{
			const AutomationPoint* from = nullptr;
			for (const auto& [id, point] : pass.trim ? pass.trimBefore : pass.before)
				if (point.position.value <= position &&
					(from == nullptr || point.position.value >= from->position.value))
					from = &point;
			return from == nullptr || from->shape == AutomationShape::Step ? AutomationShape::Step
																		   : AutomationShape::Linear;
		};
		switch (mode)
		{
		case AutomationWriteMode::Touch:
		{
			// On punch out the control returns to the previously set value (p. 886), over the return time (p. 894).
			const int64_t back =
				inBase(linear + std::llround(project.automationSettings.returnTime * project.sampleRate));
			const std::optional<double> returned = pass.trim ? std::optional<double>{trimValueAt(pass.trimBefore, back)}
															 : curveValueAt(project, pass.before, back);
			if (previous && returned && back > at)
			{
				pointAt(at, found, AutomationShape::Linear, false);
				for (auto it = curve.begin(); it != curve.end();)
				{
					if (it->second.position.value > at && it->second.position.value < back)
						it = curve.erase(it);
					else
						++it;
				}
				pointAt(back, *returned, previousShape(back), false);
			}
			else if (previous)
			{
				pointAt(at, *previous, previousShape(at), false);
			}
			else
			{
				pointAt(at, pass.lastValue, AutomationShape::Step, true);
			}
			break;
		}
		case AutomationWriteMode::Latch:
		case AutomationWriteMode::Crossover:
			// The last value is kept until the pass ends (pp. 886-887); a trim ends there.
			pointAt(at, found, AutomationShape::Step, endsInGap);
			if (pass.trim)
				addPoint(at, *previous, previousShape(at), false);
			break;
		}
		// The fill options (pp. 890-891): each writes one value across its section, overwriting what is there; not
		// where the control is still held, which is no punch out.
		if (!held && m_automationSettings.fillToPunch)
		{
			// From the punch out back to where the pass punched in: the found value, the values written while
			// moving to find it deleted.
			for (auto it = curve.begin(); it != curve.end();)
			{
				if (it->second.position.value > pass.punchIn && it->second.position.value < at)
					it = curve.erase(it);
				else
					++it;
			}
			pointAt(pass.punchIn, found, AutomationShape::Step, false);
		}
		if (!held && m_automationSettings.fillToStart)
		{
			// From the punch out to the start of the project.
			for (auto it = curve.begin(); it != curve.end();)
			{
				if (it->second.position.value < at)
					it = curve.erase(it);
				else
					++it;
			}
			pointAt(0, found, AutomationShape::Step, false);
		}
		if (!held && m_automationSettings.fillToEnd)
		{
			// From the punch out to the end of the project the old curve is overwritten with the found value
			// (pp. 890-891, "the automation curve takes the found value setting, from where you punched out to the
			// end of the project"), whatever the write mode, so the value holds there even with virgin territory.
			for (auto it = curve.begin(); it != curve.end();)
			{
				if (it->second.position.value > at)
					it = curve.erase(it);
				else
					++it;
			}
			pointAt(at, found, AutomationShape::Step, false);
			pointAt(longestPosition(project, base), found, AutomationShape::Step, false);
		}
		if (!held && m_automationSettings.fillLoop)
		{
			// Within the left and right locators.
			const int64_t left = time::rebase(
				{time::TimeBase::Linear, transport.at("left").get<int64_t>()}, base, project.tempo, project.sampleRate)
									 .value;
			const int64_t right = time::rebase(
				{time::TimeBase::Linear, transport.at("right").get<int64_t>()}, base, project.tempo, project.sampleRate)
									  .value;
			if (left < right)
			{
				for (auto it = curve.begin(); it != curve.end();)
				{
					if (it->second.position.value > left && it->second.position.value < right)
						it = curve.erase(it);
					else
						++it;
				}
				pointAt(left, found, AutomationShape::Step, false);
				pointAt(right, found, AutomationShape::Linear, false);
				// A trim ends at the right locator, unless that lies inside the pass, which goes on from there.
				if (pass.trim && (right <= pass.punchIn || right >= at))
					addPoint(right, trimValueAt(pass.trimBefore, right), previousShape(right), false);
			}
		}
		if (!held && m_automationSettings.fillGaps && !pass.trim)
		{
			// Every gap between the lane's points is filled with the last value the pass found (p. 891). Trim
			// changes only existing automation: there, it has no effect (p. 891).
			std::vector<int64_t> gaps;
			for (const auto& [id, point] : curve)
			{
				const int64_t gapAt = point.position.value;
				if (point.terminator &&
					std::any_of(curve.begin(), curve.end(),
						[gapAt](const auto& other) { return other.second.position.value > gapAt; }))
					gaps.push_back(gapAt);
			}
			for (const int64_t gapAt : gaps)
				pointAt(gapAt, found, AutomationShape::Step, false);
		}
		if (pass.trim)
			writeTrim(project, lane, pass.before, pass.trimCurve);
		m_automationPasses.erase(lane.id);
		context.emit("automationLane.changed", {{"lane", toJson(lane)}});
		// A one-shot fill option is off again after its pass, once no lane of it writes any more (pp. 891-892).
		if (held ||
			std::any_of(m_automationPasses.begin(), m_automationPasses.end(),
				[](const auto& each) { return each.second.active; }))
			return;
		bool spent = false;
		for (const FillSetting& fill : g_fillSettings)
			if (m_automationSettings.*fill.once)
			{
				m_automationSettings.*fill.on = false;
				m_automationSettings.*fill.once = false;
				spent = true;
			}
		if (spent)
			context.emit("automation.changed", automationSettingsJson());
	}

	Json ProjectModel::automationSettingsJson() const
	{
		const AutomationUserSettings& settings = m_automationSettings;
		Json result = toJson(m_project.automationSettings);
		result.update({{"followsEvents", settings.followsEvents}, {"virginTerritory", m_project.virginTerritory},
			{"writeMode", automationWriteModeName(settings.writeMode)}, {"trim", settings.trim}});
		for (const FillSetting& fill : g_fillSettings)
		{
			result[fill.name] = settings.*fill.on;
			result[fill.onceName] = settings.*fill.once;
		}
		Json writing = Json::array();
		for (const auto& [id, pass] : m_automationPasses)
			if (pass.active)
				writing.push_back(id);
		result["writingLanes"] = std::move(writing);
		result["writingDeltas"] = writingDeltas();
		return result;
	}

	std::vector<ObjectId> ProjectModel::punchOutPasses(
		Project& project, CommandContext& context, const Json& transport, bool held, const Json* destination)
	{
		std::vector<ObjectId> running;
		for (const auto& [id, pass] : m_automationPasses)
			if (pass.active)
				running.push_back(id);
		// The released lanes first: a held lane's pass goes on, so it has to run still when the last released one
		// asks whether a one-shot fill option is spent.
		std::stable_partition(running.begin(), running.end(),
			[this, held](ObjectId id) { return !(held && m_automationPasses.at(id).held); });
		for (const ObjectId id : running)
		{
			// The pass ends keeping the last value, without the fill options, only where its own control is still
			// held, and playback jumped with Continue Writing on Transport Jump.
			const bool passHeld = m_automationPasses.at(id).held;
			AutomationLane& lane = project.automation.at(id);
			const ObjectId owner = lane.bus != 0 ? lane.bus : lane.track;
			if (destination != nullptr && lane.target.type == AutomationTargetType::Volume &&
				faderWritePosition(project, owner, *destination).delay != 0)
				punchOutJumpedFader(project, context, lane, transport, *destination, held);
			else
				punchOutLane(project, context, lane, m_automationPasses.at(id), transport, held && passHeld);
		}
		return running;
	}

	void ProjectModel::endPassOfLane(Project& project, CommandContext& context, ObjectId laneId)
	{
		m_pendingFaderWrites.erase(laneId);
		const auto pass = m_automationPasses.find(laneId);
		if (pass == m_automationPasses.end())
			return;
		if (!pass->second.active)
		{
			m_automationPasses.erase(pass); // the control released: a lane a jump punched out writes again
			return;
		}
		punchOutLane(project, context, project.automation.at(laneId), pass->second, context.call("transport.get"));
	}

	Json ProjectModel::switchAllAutomation(Project& project, CommandContext& context)
	{
		const Json& parameters = context.parameters();
		const std::string toggle = parameters.value("toggle", std::string());
		require(toggle.empty() ? parameters.contains("read") || parameters.contains("write") : parameters.size() == 1,
			"give read or write, or toggle alone");
		Json lanes = Json::array();
		Json tracks = Json::array();
		Json busses = Json::array();
		const bool running = std::any_of(
			m_automationPasses.begin(), m_automationPasses.end(), [](const auto& each) { return each.second.active; });
		const auto endPasses = [&]
		{
			for (const auto& entry : project.automation)
				endPassOfLane(project, context, entry.first);
		};
		if (toggle == "write" && running) // as a track's own W (p. 872)
		{
			for (const auto& [id, pass] : m_automationPasses)
				if (pass.active)
					lanes.push_back(id);
			endPasses();
			return {{"lanes", std::move(lanes)}, {"tracks", std::move(tracks)}, {"busses", std::move(busses)}};
		}
		std::optional<bool> reads;
		if (toggle == "read")
			reads = std::none_of(project.automation.begin(), project.automation.end(),
				[](const auto& each) { return each.second.read; });
		else if (parameters.contains("read"))
			reads = parameters.at("read").get<bool>();
		const bool switchesWrite = parameters.contains("write") || toggle == "write";
		const bool write = toggle == "write" ? std::none_of(project.automation.begin(), project.automation.end(),
												   [](const auto& each) { return each.second.write; }) &&
				std::none_of(project.trackById.begin(), project.trackById.end(),
					[](const auto& each) { return each.second.writeAutomation; }) &&
				std::none_of(
					project.busses.begin(), project.busses.end(), [](const Bus& bus) { return bus.writeAutomation; })
											 : parameters.value("write", false);
		if (switchesWrite)
		{
			for (auto& [id, track] : project.trackById)
				if (track.channel != 0 && track.writeAutomation != write)
				{
					track.writeAutomation = write;
					context.emit("track.changed", {{"track", toJson(track)}});
					tracks.push_back(id);
				}
			const std::vector<Bus> previous = project.busses;
			for (Bus& bus : project.busses)
				if (bus.writeAutomation != write)
				{
					bus.writeAutomation = write;
					busses.push_back(bus.id);
				}
			announceBusses(previous, project.busses, context);
		}
		for (auto& [id, lane] : project.automation)
		{
			// Turning Write Automation on turns reading on, as for a single track (p. 871).
			const bool read = reads.value_or((switchesWrite && write) || lane.read);
			const bool writes = lane.write && (!switchesWrite || write);
			if (lane.read == read && lane.write == writes)
				continue;
			lane.read = read;
			lane.write = writes;
			context.emit("automationLane.changed", {{"lane", toJson(lane)}});
			lanes.push_back(id);
		}
		// Punches the running passes out (p. 885) and releases the lanes that a jump blocked, as track.set does.
		const bool turnsWriteOff = switchesWrite && !write;
		if (turnsWriteOff)
			endPasses();
		if (lanes.empty() && tracks.empty() && busses.empty() && !(turnsWriteOff && running))
			context.markUnchanged(); // no undo step for what is so already
		return {{"lanes", std::move(lanes)}, {"tracks", std::move(tracks)}, {"busses", std::move(busses)}};
	}

	Json ProjectModel::freezeTrims(
		Project& project, CommandContext& context, const std::function<bool(const AutomationLane&)>& which)
	{
		Json frozen = Json::array();
		for (auto& [id, lane] : project.automation)
		{
			if (lane.trim.empty() || !which(lane))
				continue;
			endPassOfLane(project, context, id);
			freezeLaneTrim(project, lane);
			context.emit("automationLane.changed", {{"lane", toJson(lane)}});
			frozen.push_back(id);
		}
		return frozen;
	}

	void ProjectModel::beginSelectionSolo(const std::vector<ObjectId>& tracks, CommandContext& context)
	{
		if (m_selectionSoloActive)
			restoreSelectionSolo(context);
		std::set<ObjectId> targets;
		for (const ObjectId track : tracks)
		{
			const auto found = m_project.trackById.find(track);
			if (found == m_project.trackById.end() || found->second.channel == 0 ||
				m_project.channels.count(found->second.channel) == 0)
				continue;
			targets.insert(found->second.channel);
		}
		if (targets.empty())
			return;
		m_selectionSoloBefore.clear();
		bool changed = false;
		for (auto& [id, channel] : m_project.channels)
		{
			m_selectionSoloBefore.emplace(id, channel.solo);
			const bool solo = targets.count(id) != 0;
			if (channel.solo == solo)
				continue;
			channel.solo = solo;
			context.emit("channel.changed", {{"channel", toJson(channel)}});
			changed = true;
		}
		m_selectionSoloActive = true;
		if (!changed)
			return;
		const bool saved = m_savedRevision == m_revision;
		const bool autoSaved = m_autoSavedRevision == m_revision;
		publish();
		if (saved)
			m_savedRevision = m_revision;
		if (autoSaved)
			m_autoSavedRevision = m_revision;
	}

	Project ProjectModel::asSaved(std::vector<ObjectId>* outdated) const
	{
		Project project = m_project;
		useSaved(project, outdated);
		if (m_transportState)
			project.transport = m_transportState();
		return project;
	}

	void ProjectModel::useSaved(Project& project, std::vector<ObjectId>* outdated) const
	{
		for (auto& entry : project.channels)
			entry.second.recordFollows = false; // the selection's, never a file's (#2887)
		std::map<std::string, std::string> names;
		for (const auto& [id, channel] : project.channels)
			if (isPluginId(channel.instrument) && processors::findBuiltin(channel.instrument) == nullptr)
				names[channel.instrument] = instrumentName(channel.instrument);
		project.instrumentNames = std::move(names);
		if (m_selectionSoloActive)
			for (const auto& [id, solo] : m_selectionSoloBefore)
				if (const auto channel = project.channels.find(id); channel != project.channels.end())
					channel->second.solo = solo;
		for (const auto& [id, live] : liveStates(std::nullopt, outdated))
		{
			if (const auto slot = project.slots.find(id); slot != project.slots.end())
				live.store(slot->second.plugin, slot->second.state, slot->second.parameters);
			else if (const auto channel = project.channels.find(id); channel != project.channels.end())
				live.store(
					channel->second.instrument, channel->second.instrumentState, channel->second.instrumentParameters);
		}
	}

	plugins::SlotInstances::LiveStates ProjectModel::liveStates(const std::optional<std::vector<ObjectId>>& slots,
		std::vector<ObjectId>* outdated, const Project* project) const
	{
		return liveStates(slots, automatedStaticValues(project != nullptr ? *project : m_project), outdated);
	}

	plugins::SlotInstances::LiveStates ProjectModel::liveStates(const std::optional<std::vector<ObjectId>>& slots,
		StaticValues automated, std::vector<ObjectId>* outdated) const
	{
		if (!m_slotPresets.saveStates)
			return {};
		const plugins::SlotInstances::PendingStates pending = m_slotPresets.saveStates(slots);
		pending.wait();
		std::vector<ObjectId> late;
		plugins::SlotInstances::LiveStates states = pending.get(&late);
		if (!late.empty())
			logging::warning("{} plugins didn't tell their state in time; what they saved last is used", late.size());
		if (outdated != nullptr)
			*outdated = std::move(late);
		for (auto& [id, live] : states)
			live.automated = std::move(automated[id]);
		return states;
	}

	ProjectModel::StaticValues ProjectModel::automatedStaticValues(const Project& project)
	{
		std::map<ObjectId, std::map<uint32_t, double>> values;
		for (const auto& [slot, parameter] : movedParameters(project, false))
		{
			// The value set, unless there is none or the plugin reported another one since (channelAutomation).
			const auto effect = project.slots.find(slot);
			if (effect == project.slots.end() && project.channels.count(slot) == 0)
				continue;
			const std::map<uint32_t, double>& parameters = effect != project.slots.end()
				? effect->second.parameters
				: project.channels.at(slot).instrumentParameters;
			const auto set = parameters.find(parameter);
			if (set != parameters.end())
				values[slot][parameter] = set->second;
			if (const auto reported = project.pluginParameters.find(slot); reported != project.pluginParameters.end())
				for (const PluginParameter& each : reported->second)
					if (each.id == parameter && (each.fromPlugin || set == parameters.end()))
						values[slot][parameter] = each.value;
		}
		return values;
	}

	namespace
	{
		// How the engine makes the plugin of a slot, or of a hosted instrument by its channel's id: another way, or
		// none any more, and it makes a new plugin (SlotInstances::update).
		struct PluginInstance
		{
			std::string plugin;
			int channels = 0;
			std::shared_ptr<const std::vector<uint8_t>> state;
		};

		// The format a channel's post-fader slots run in: its panner's output, which depends on what the channel plays
		// into first (compile).
		ChannelFormat postFaderFormat(const Project& project, const Channel& channel)
		{
			const ChannelFormat width = destinationFormat(project, channel);
			const ChannelFormat panned =
				pannerOutput(channelPannerFor(channel.format, width, channel.channelPanner), width);
			return panned == ChannelFormat::None ? channel.format : panned;
		}

		// The hosted plugins that run for a project, without the built-in ones, whose parameters are all they have.
		// As compile and AudioEngine::attachSlots pick them.
		std::map<ObjectId, PluginInstance> pluginInstances(const Project& project)
		{
			std::map<ObjectId, PluginInstance> instances;
			for (const auto& [id, track] : project.trackById)
			{
				const auto found = project.channels.find(track.channel);
				if (found == project.channels.end())
					continue;
				const Channel& channel = found->second;
				if (channel.instrumentActive && !track.frozen &&
					hostedInstrumentChannel(project, channel.id) != nullptr)
					instances[channel.id] = {channel.instrument, channelCount(channel.format), channel.instrumentState};
				for (size_t i = 0; i < channel.slots.size(); ++i)
				{
					const Slot& slot = project.slots.at(channel.slots[i]);
					const bool preFader = i < channel.preFaderSlots;
					if (processors::findBuiltinPlugin(slot.plugin) != nullptr ||
						(track.frozen && track.frozen->inserts && preFader))
						continue;
					ChannelFormat format = preFader ? channel.format : postFaderFormat(project, channel);
					if (format == ChannelFormat::Mono && slot.splitLeft != 0 && slot.splitRight != 0)
						format = ChannelFormat::Stereo;
					instances[slot.id] = {slot.plugin, channelCount(format), slot.state};
				}
			}
			for (const Bus& bus : project.busses)
				for (const ObjectId id : bus.slots)
					if (const Slot& slot = project.slots.at(id); processors::findBuiltinPlugin(slot.plugin) == nullptr)
						instances[id] = {slot.plugin, channelCount(bus.format), slot.state};
			return instances;
		}

		// The plugins that stop between the two, also those that come back as new ones.
		std::vector<ObjectId> stoppedPlugins(
			const std::map<ObjectId, PluginInstance>& before, const std::map<ObjectId, PluginInstance>& after)
		{
			std::vector<ObjectId> stopped;
			for (const auto& [id, was] : before)
				if (const auto now = after.find(id); now == after.end() ||
					std::tie(now->second.plugin, now->second.channels, now->second.state) !=
						std::tie(was.plugin, was.channels, was.state))
					stopped.push_back(id);
			return stopped;
		}

		// Gives a slot, or the channel of a hosted instrument, its plugin's state (LiveState::store). Returns whether
		// that changed the values set.
		bool storeLive(Project& project, ObjectId id, const plugins::SlotInstances::LiveState& live)
		{
			const auto store = [&live](const std::string& plugin, plugins::SlotInstances::LiveState::State& state,
								   std::map<uint32_t, double>& parameters)
			{
				const std::map<uint32_t, double> before = parameters;
				live.store(plugin, state, parameters);
				return parameters != before;
			};
			if (const auto slot = project.slots.find(id); slot != project.slots.end())
				return store(slot->second.plugin, slot->second.state, slot->second.parameters);
			if (const auto channel = project.channels.find(id); channel != project.channels.end())
				return store(
					channel->second.instrument, channel->second.instrumentState, channel->second.instrumentParameters);
			return false;
		}
	}

	void ProjectModel::announceStored(ObjectId id, CommandContext& context) const
	{
		if (m_project.slots.count(id) != 0)
			context.emit("plugin.changed", {{"slot", describeSlot(m_project, id)}});
		else
			context.emit("channel.changed", {{"channel", toJson(m_project.channels.at(id))}});
	}

	plugins::SlotInstances::LiveStates ProjectModel::keepStoppedPlugins(const Project& before, CommandContext& context)
	{
		const auto states = [](const Project& project, ObjectId id)
		{
			const auto slot = project.slots.find(id);
			const auto channel = project.channels.find(id);
			if (slot != project.slots.end())
				return slot->second.state;
			return channel != project.channels.end() ? channel->second.instrumentState : nullptr;
		};
		std::vector<ObjectId> stopped = stoppedPlugins(pluginInstances(before), pluginInstances(m_project));
		if (m_liveSettings) // which has them already
			stopped.erase(std::remove(stopped.begin(), stopped.end(), m_liveSettings->first), stopped.end());
		if (stopped.empty())
			return {};
		plugins::SlotInstances::LiveStates kept = liveStates(stopped, nullptr, &before);
		for (const auto& [id, live] : kept)
			// One that comes back, such as a frozen track's, unless the edit gave it another state.
			if (states(before, id) == states(m_project, id) && storeLive(m_project, id, live))
				announceStored(id, context);
		return kept;
	}

	void ProjectModel::applyStep(HistoryStep& step, Direction direction, CommandContext& context)
	{
		const std::map<ObjectId, PluginInstance> before = pluginInstances(m_project);
		StaticValues automated = automatedStaticValues(m_project);
		// What the step can take away.
		std::map<ObjectId, Slot> slots;
		std::map<ObjectId, Channel> channels;
		for (const ObjectChange<Slot>& change : step.change.slots)
			if (const auto slot = m_project.slots.find(change.id); slot != m_project.slots.end())
				slots.insert(*slot);
		for (const ObjectChange<Channel>& change : step.change.channels)
			if (before.count(change.id) != 0)
				channels.insert(*m_project.channels.find(change.id));

		apply(m_project, step.change, direction);
		std::vector<ObjectId> stopped = stoppedPlugins(before, pluginInstances(m_project));
		// Settings that the step replaces are the step's own: redo gives the ones it stored (#2986).
		stopped.erase(std::remove_if(stopped.begin(), stopped.end(),
						  [this, &before](ObjectId id)
						  {
							  const auto slot = m_project.slots.find(id);
							  const auto channel = m_project.channels.find(id);
							  const PluginInstance& was = before.at(id);
							  if (slot != m_project.slots.end())
								  return slot->second.plugin == was.plugin && slot->second.state != was.state;
							  return channel != m_project.channels.end() && channel->second.instrument == was.plugin &&
								  channel->second.instrumentState != was.state;
						  }),
			stopped.end());
		if (stopped.empty())
			return;
		plugins::SlotInstances::LiveStates states = liveStates(stopped, std::move(automated), nullptr);
		for (const ObjectId id : stopped)
		{
			const auto live = states.find(id);
			// One that stays, such as an unfrozen track's that is frozen again.
			const std::string& plugin = before.at(id).plugin;
			const auto slot = m_project.slots.find(id);
			const auto channel = m_project.channels.find(id);
			if ((slot != m_project.slots.end() && slot->second.plugin == plugin) ||
				(channel != m_project.channels.end() && channel->second.instrument == plugin))
			{
				if (live != states.end() && storeLive(m_project, id, live->second))
					announceStored(id, context);
				continue;
			}
			// One that goes, such as an insert that is undone: the step puts it back as it is now.
			const auto keep = [&](auto& changes, auto& taken, auto state, auto parameters, auto name)
			{
				const auto old = taken.find(id);
				const auto change =
					std::find_if(changes.begin(), changes.end(), [id](const auto& each) { return each.id == id; });
				if (old == taken.end() || change == changes.end())
					return;
				auto& gone = direction == Direction::Undo ? change->after : change->before;
				if (!gone || (*gone).*name != plugin)
					return;
				if (live != states.end())
					live->second.store(plugin, old->second.*state, old->second.*parameters);
				(*gone).*state = old->second.*state;
				(*gone).*parameters = old->second.*parameters;
			};
			keep(step.change.slots, slots, &Slot::state, &Slot::parameters, &Slot::plugin);
			keep(step.change.channels, channels, &Channel::instrumentState, &Channel::instrumentParameters,
				&Channel::instrument);
		}
	}

	void ProjectModel::restoreSelectionSolo(CommandContext& context)
	{
		if (!m_selectionSoloActive)
			return;
		m_selectionSoloActive = false;
		bool changed = false;
		for (auto& [id, channel] : m_project.channels)
		{
			const auto found = m_selectionSoloBefore.find(id);
			if (found == m_selectionSoloBefore.end() || channel.solo == found->second)
				continue;
			channel.solo = found->second;
			context.emit("channel.changed", {{"channel", toJson(channel)}});
			changed = true;
		}
		m_selectionSoloBefore.clear();
		if (!changed)
			return;
		const bool saved = m_savedRevision == m_revision;
		const bool autoSaved = m_autoSavedRevision == m_revision;
		publish();
		if (saved)
			m_savedRevision = m_revision;
		if (autoSaved)
			m_autoSavedRevision = m_revision;
	}

	void ProjectModel::transportCommandRan(
		CommandContext& context, const std::string& command, const Json& before, const Json& transport)
	{
		const bool stopped = !transport.at("playing").get<bool>();
		if (stopped)
			restoreSelectionSolo(context);
		if (!(m_records && m_records()))
			if (const std::optional<std::set<ObjectId>> waiting = std::exchange(m_waitingSelection, std::nullopt))
				followSelection(*waiting, context);
		// A locate while playing, and an arranger jump while playing (arranger.goToStep, arranger.trigger), are
		// transport jumps for write passes (reference manual p. 894 names the arranger functions next to cycle mode).
		const bool arrangerJump = command == "arranger.goToStep" || command == "arranger.trigger";
		// Re-Record (p. 339) jumps back to where the recording started.
		const Json& parameters = context.parameters();
		const bool again = before.at("recording").get<bool>() && !before.at("countingIn").get<bool>() &&
			transport.at("recordMode") == "reRecord" &&
			((command == "transport.record" && parameters.value("record", true)) ||
				(command == "transport.toggle" && parameters.value("setting", "") == "record"));
		const bool jumped =
			(command == "transport.locate" || arrangerJump || again) && before.at("playing").get<bool>() && !stopped;
		if (!stopped && !jumped)
			return;
		// Controller input and the parameter changes a plugin made itself that playback played before the stop or jump
		// may still wait on the audio thread: write them before the passes punch out, so the take keeps them and they
		// join the pass this command ends (#70).
		const Project old = m_project;
		const bool hadPending = !m_pendingFaderWrites.empty();
		m_pendingFaderWrites.clear();
		m_waitsForFaderWrites = false;
		bool wrote = writeControllerAutomation(m_project, context, before);
		wrote = flushPluginChanges(m_project, context, before) || wrote;
		if (m_automationPasses.empty())
		{
			if (hadPending)
				publishAsSaved();
			return;
		}
		// Playback stopped, or jumped: every running write pass punches out where playback was, not where the
		// cursor went (the start position with returnToStart, the locate's target; reference manual p. 885). The
		// points join this transport command's undo step.
		Json where = transport;
		where["position"] = before.at("position");
		std::vector<ObjectId> ended;
		if (stopped)
		{
			ended = punchOutPasses(m_project, context, where);
			m_automationPasses.clear(); // a stop releases the controls that jumps punched out
		}
		else
		{
			// Forward and rewind (a locate by seconds) punch out, and so does a locate or an arranger jump, unless
			// Continue Writing on Transport Jump is on: then the control is still held, and the lane writes on at
			// the new position (p. 894). Otherwise only a lane whose control is held across the jump writes nothing
			// more until the control is released; one released before the jump writes on from the next touch.
			const bool continues = m_project.automationSettings.continueOnTransportJump;
			std::map<ObjectId, bool> held; // the running passes' controls, before the punch out erases them
			for (const auto& [id, pass] : m_automationPasses)
				if (pass.active)
					held[id] = pass.held;
			const bool forwardOrRewind = context.parameters().contains("by");
			ended = punchOutPasses(
				m_project, context, where, continues && !forwardOrRewind, forwardOrRewind ? nullptr : &transport);
			if (!continues)
				for (const auto& [id, passHeld] : held)
					if (passHeld)
						m_automationPasses[id].blocked = true;
		}
		if (!ended.empty() || wrote)
		{
			record("Punch out automation write", old, std::nullopt, context);
			publish();
		}
		else if (hadPending)
		{
			publishAsSaved();
		}
		announceWriting(context);
	}

	void ProjectModel::announceWriting(CommandContext& context)
	{
		// A lane removed while its pass ran (automationLane.remove, track.remove) takes its pass with it.
		for (auto pass = m_automationPasses.begin(); pass != m_automationPasses.end();)
			pass = m_project.automation.count(pass->first) != 0 ? std::next(pass) : m_automationPasses.erase(pass);
		for (auto pending = m_pendingFaderWrites.begin(); pending != m_pendingFaderWrites.end();)
			pending = m_project.automation.count(pending->first) != 0 ? std::next(pending)
																	  : m_pendingFaderWrites.erase(pending);
		m_waitsForFaderWrites = !m_pendingFaderWrites.empty();
		std::vector<ObjectId> writing;
		for (const auto& [id, pass] : m_automationPasses)
			if (pass.active)
				writing.push_back(id);
		Json deltas = writingDeltas();
		if (writing == m_announcedWriting && deltas == m_announcedDeltas)
			return;
		m_announcedWriting = writing;
		m_announcedDeltas = deltas;
		context.emit(
			"automation.writing", {{"writingLanes", std::move(writing)}, {"writingDeltas", std::move(deltas)}});
	}

	Json ProjectModel::writingDeltas() const
	{
		Json deltas = Json::array();
		for (const auto& [id, pass] : m_automationPasses)
			if (pass.active && pass.delta)
				deltas.push_back({{"lane", id}, {"delta", *pass.delta}});
		return deltas;
	}

	bool ProjectModel::endLappedPasses(Project& project, CommandContext& context, const Json& transport, ObjectId only)
	{
		// A pass whose lane saw the cycle lap or the arranger turn since its last write punches out where playback was,
		// and a held control blocks the lane until it is released, as the lane's next write would (p. 894).
		std::vector<ObjectId> lapped;
		for (const auto& [id, pass] : m_automationPasses)
			if ((only == 0 || id == only) && pass.active &&
				(pass.lap != transport.at("laps").get<uint64_t>() ||
					pass.arrangerJumps != transport.at("arrangerJumps").get<uint64_t>()))
				lapped.push_back(id);
		for (const ObjectId id : lapped)
		{
			AutomationPass& pass = m_automationPasses.at(id);
			const bool held = pass.held;
			AutomationLane& lane = project.automation.at(id);
			const ObjectId owner = lane.bus != 0 ? lane.bus : lane.track;
			if (lane.target.type == AutomationTargetType::Volume &&
				faderWritePosition(project, owner, transport).delay != 0)
				punchOutJumpedFader(
					project, context, lane, transport, transport, project.automationSettings.continueOnTransportJump);
			else
				punchOutLane(project, context, lane, pass, transport, false);
			if (!project.automationSettings.continueOnTransportJump && held)
				m_automationPasses[id].blocked = true;
		}
		return !lapped.empty();
	}

	namespace
	{
		// A new empty project that gets the last used bus configuration (audio.lastBusConfiguration), as the engine's
		// first project does: the start screen's Close, headless runs and MCP clients stay in it (#2218).
		Project newConfiguredProject(const Json& configuration)
		{
			Project project = newProject();
			for (const BusDirection direction : {BusDirection::Input, BusDirection::Output})
				applyBusConfiguration(project, direction, configuration);
			return project;
		}
	}

	namespace
	{
		bool holdsLockedTrack(const Project& project)
		{
			return std::any_of(project.trackById.begin(), project.trackById.end(),
				[](const auto& entry) { return entry.second.lock && hasVersions(entry.second.type); });
		}

		// What requireLockedKept reads of the project before an edit, without the other tracks' notes (#426).
		Project lockedOf(const Project& project)
		{
			Project copy;
			copy.tempo = project.tempo;
			copy.sampleRate = project.sampleRate;
			copy.clips = project.clips;
			copy.media = project.media;
			for (const auto& [id, track] : project.trackById)
				if (track.lock && hasVersions(track.type))
					copy.trackById.emplace(id, track);
			const auto take = [&copy](const auto& items, auto& taken)
			{
				for (const auto& [id, item] : items)
					if (copy.trackById.count(item.track) != 0)
						taken.emplace(id, item);
			};
			take(project.audioEvents, copy.audioEvents);
			take(project.audioParts, copy.audioParts);
			take(project.midiParts, copy.midiParts);
			take(project.patterns, copy.patterns);
			return copy;
		}

		// Whether an edit left the inactive versions of a locked track as they were; their names may change. A track
		// without versions of its own has its first one, whose events are the project's (versionsOf).
		bool sameVersions(const std::vector<TrackVersion>& a, const std::vector<TrackVersion>& b)
		{
			if (a.empty() || b.empty())
				return std::max(a.size(), b.size()) <= 1;
			return std::equal(a.begin(), a.end(), b.begin(), b.end(),
				[](const TrackVersion& x, TrackVersion y)
				{
					y.name = x.name;
					return x == y;
				});
		}

		// A locked track's events, parts, patterns and track versions stay as they are (reference manual pp. 171-180,
		// #2929): refuses an edit, whichever command it is, that added, changed, moved or removed one. What only
		// follows something else may change: the units of positions and lengths, which the tempo, the sample rate, the
		// track's time base and the rate of a clip's file set, and the bookkeeping of the shared copies and of the
		// split pieces that lie on other tracks.
		void requireLockedKept(const Project& before, const Project& after)
		{
			const bool retimed = !(before.tempo == after.tempo) || before.sampleRate != after.sampleRate;
			std::map<ObjectId, bool> locked; // by track: whether its positions are measured anew
			for (const auto& [id, track] : before.trackById)
				if (track.lock && hasVersions(track.type))
				{
					const auto now = after.trackById.find(id);
					const bool measured =
						retimed || (now != after.trackById.end() && now->second.timeBase != track.timeBase);
					locked[id] = measured;
					require(now == after.trackById.end()
							? track.versions.size() <= 1
							: measured || sameVersions(track.versions, now->second.versions),
						track.name + " is locked");
				}
			if (locked.empty())
				return;
			const auto compare = [&before, &locked](const auto& old, const auto& now, const auto& same)
			{
				const auto next = [&locked](auto at, const auto& items)
				{
					return std::find_if(at, items.end(),
						[&locked](const auto& entry) { return locked.count(entry.second.track) != 0; });
				};
				auto a = next(old.begin(), old);
				auto b = next(now.begin(), now);
				while (a != old.end() || b != now.end())
				{
					const bool gone = b == now.end() || (a != old.end() && a->first < b->first);
					const ObjectId track = gone ? a->second.track : b->second.track;
					require(a != old.end() && b != now.end() && a->first == b->first && a->second.track == track &&
							(locked.at(track) || same(a->second, b->second)),
						before.trackById.at(track).name + " is locked");
					a = next(std::next(a), old);
					b = next(std::next(b), now);
				}
			};
			const auto rate = [](const Project& project, const AudioEvent& event)
			{
				const auto clip = project.clips.find(event.clip);
				const auto media =
					clip == project.clips.end() ? project.media.end() : project.media.find(clip->second.media);
				return media == project.media.end() ? 0.0 : media->second.sampleRate;
			};
			compare(before.audioEvents, after.audioEvents,
				[&](const AudioEvent& a, AudioEvent b)
				{
					b.rank = a.rank;
					return a == b || (a.clip == b.clip && rate(before, a) != rate(after, b));
				});
			// Splitting a piece on another track may rank a split's pieces anew (event.split), but not in another
			// order.
			const auto stacked = [&locked](const Project& project)
			{
				std::vector<std::tuple<ObjectId, int64_t, ObjectId>> keys;
				for (const auto& [id, event] : project.audioEvents)
					if (locked.count(event.track) != 0)
						keys.push_back(stackKey(event));
				std::sort(keys.begin(), keys.end());
				std::vector<ObjectId> order;
				order.reserve(keys.size());
				for (const auto& key : keys)
					order.push_back(std::get<2>(key));
				return order;
			};
			const std::vector<ObjectId> order = stacked(before);
			const std::vector<ObjectId> now = stacked(after);
			if (const auto moved = std::mismatch(order.begin(), order.end(), now.begin(), now.end()).first;
				moved != order.end())
				throw CommandError(before.trackById.at(before.audioEvents.at(*moved).track).name + " is locked");
			compare(before.audioParts, after.audioParts,
				[](const AudioPart& a, AudioPart b)
				{
					b.shared = a.shared;
					return a == b;
				});
			compare(before.midiParts, after.midiParts,
				[](const MidiPart& a, const MidiPart& b)
				{
					if (a.shared == b.shared)
						return sameProperties(a, b) && sameContents(a, b);
					MidiPart other = b;
					other.shared = a.shared;
					return sameProperties(a, other) && sameContents(a, b);
				});
			compare(before.patterns, after.patterns, std::equal_to<>());
		}
	}

	ProjectModel::ProjectModel(const Json& lastBusConfiguration)
		: m_project(newConfiguredProject(lastBusConfiguration)), m_snapshots(compile(m_project, 0))
	{
	}

	void ProjectModel::announceChange(const Project& before, const Project& after, CommandContext& context) const
	{
		announce(*this, after, difference(before, after), Direction::Redo, context);
	}

	void ProjectModel::add(Engine& engine, CommandInfo info, Handler handler)
	{
		std::string action = actionName(info.name);
		addEdit(engine, std::move(info), std::move(action), std::move(handler));
	}

	void ProjectModel::addEdit(Engine& engine, CommandInfo info, std::string action, Handler handler,
		std::function<std::string(const Json& parameters)> merge)
	{
		if (info.query)
		{
			engine.registerCommand(std::move(info),
				[this, handler = std::move(handler)](CommandContext& context) { return handler(m_project, context); });
			return;
		}
		if (info.name == "track.move")
		{
			handler = [this, move = std::move(handler)](Project& project, CommandContext& context)
			{
				const ObjectId id = context.parameters().at("track").get<ObjectId>();
				checkRenderMove(id);
				Json result = move(project, context);
				m_movingTracks.push_back(id);
				return result;
			};
		}
		if (info.name == "track.add" || info.name == "channel.set" || info.name == "instrument.createRack")
		{
			handler = [this, &engine, edit = std::move(handler)](Project& project, CommandContext& context)
			{
				std::map<ObjectId, std::string> instruments;
				for (const auto& [id, channel] : project.channels)
					instruments[id] = channel.instrument;
				Json result = edit(project, context);
				std::vector<ObjectId> loaded;
				for (const auto& [id, channel] : project.channels)
					if (const auto old = instruments.find(id);
						!channel.instrument.empty() && (old == instruments.end() || old->second != channel.instrument))
						loaded.push_back(id);
				// Edits that other commands run (runEdit), such as sampler.create's and drum.create's track.add, keep
				// the sound those commands bring.
				if (!m_instrumentLoaded || m_runningEdits > 0)
					return result;
				for (const ObjectId id : loaded)
				{
					m_instrumentLoaded(project, id, context);
					// A hosted instrument starts with its plugin's default preset (#72), as an insert slot's plugin
					// does.
					Channel& channel = project.channels.at(id);
					if (processors::findBuiltin(channel.instrument) != nullptr)
						continue;
					channel.instrumentState = defaultPluginState(engine, channel.instrument);
					if (channel.instrumentState)
						context.emit("channel.changed", {{"channel", toJson(channel)}});
				}
				// The result shows the channel as the default preset left it.
				if (result.is_object() && result.contains("channel") && result.at("channel").is_object())
					if (const auto id = result.at("channel").value("id", ObjectId{0});
						std::find(loaded.begin(), loaded.end(), id) != loaded.end())
						result["channel"] = toJson(project.channels.at(id));
				return result;
			};
		}

		if (!action.empty())
		{
			// The tempo track's Lock (reference manual p. 162): no edit changes its events while it is on (#2859),
			// whichever command it is, also in a transaction. The signature track's commands check theirs themselves.
			handler = [edit = std::move(handler)](Project& project, CommandContext& context)
			{
				if (!trackLocked(project, TrackType::Tempo))
					return edit(project, context);
				const time::TempoMap events = project.tempoTrack();
				Json result = edit(project, context);
				require(project.tempoTrack() == events, "the tempo track is locked");
				return result;
			};
			m_edits[info.name] = {info, handler};
		}
		const bool finishesRender = info.name == "track.finishRender";
		engine.registerCommand(std::move(info),
			[this, &engine, action = std::move(action), handler = std::move(handler), finishesRender,
				merge = std::move(merge)](CommandContext& context)
			{
				std::vector<ObjectId> previousMoves = std::move(m_movingTracks);
				m_movingTracks.clear();
				std::vector<FileRename> previousRenames = std::move(m_renamedFiles);
				m_renamedFiles.clear();
				struct ResetMoves
				{
					std::vector<ObjectId>& current;
					std::vector<ObjectId>& previous;
					std::vector<FileRename>& currentRenames;
					std::vector<FileRename>& previousRenames;
					~ResetMoves()
					{
						current = std::move(previous);
						currentRenames = std::move(previousRenames);
					}
				};
				const ResetMoves resetMoves{m_movingTracks, previousMoves, m_renamedFiles, previousRenames};
				const uint64_t applying = m_applyingRender;
				if (finishesRender)
					m_applyingRender = context.parameters().at("token").get<uint64_t>();
				struct ResetRender
				{
					uint64_t& value;
					uint64_t before;
					~ResetRender() { value = before; }
				};
				const ResetRender resetRender{m_applyingRender, applying};
				Project before = m_project;
				const size_t pendingFaders = m_pendingFaderWrites.size();
				// automation.set in a transaction changes these: a failed one puts them back.
				const AutomationUserSettings automationSettings = m_automationSettings;
				const std::shared_ptr<const RangeClipboard> clipboard = m_clipboard;        // and range.cut this
				const std::shared_ptr<const LaneClipboard> laneClipboard = m_laneClipboard; // and controller.cut this
				const std::shared_ptr<const AutomationPointClipboard> points = m_pointClipboard; // automationPoint.cut
				Json result;
				std::optional<ProjectChange> change; // computed here only for the render locks, else by record (#1850)
				m_liveSettings.reset();
				try
				{
					result = handler(m_project, context);
					if (context.projectOpened())
						return result; // the handler opened a new project, which published and cleared the history
					if (context.unchanged())
					{
						m_project = std::move(before);
						if (pendingFaders != m_pendingFaderWrites.size())
							publishAsSaved(); // restore a fader's reading after a cancelled or blocked write
						keepAutomationUserSettings(engine, context, automationSettings);
						return result;
					}
					if (context.ignoresPluginParameters())
						before.pluginParameters = m_project.pluginParameters;
					const plugins::SlotInstances::LiveStates stopped = keepStoppedPlugins(before, context);
					syncSharedParts(sharedPartsOf(before), m_project, context);
					extendTrackClips(m_project, context);
					midi::adoptPatterns(m_project, context);
					followTrackFolders(m_project, context, before);
					followTrackLayout(m_project, context, before);
					if (!action.empty()) // a transaction checks after each of its commands, which may lock or unlock
						requireLockedKept(before, m_project);
					if (!m_trackRenders.empty())
					{
						change = difference(before, m_project);
						checkRenderLocks(m_project, {&*change});
					}
					// Nothing refuses the edit from here on: before gets the plugins' states only now, as a refused one
					// puts it back.
					for (const auto& [id, live] : stopped)
						storeLive(before, id, live);
					if (!stopped.empty())
						change.reset();
					if (m_liveSettings)
					{
						takeLiveSettings(before, m_liveSettings->first, m_liveSettings->second);
						change = difference(before, m_project);
						markLiveSettings(*change, m_liveSettings->first, before, m_project);
					}
				}
				catch (...)
				{
					m_project = std::move(before);
					m_automationSettings = automationSettings;
					m_clipboard = clipboard;
					m_laneClipboard = laneClipboard;
					m_pointClipboard = points;
					tieUnfrozenFiles(0);
					giveBackLiveSettings();
					takeBackRenames();
					throw;
				}
				announceWarpedEvents(before, m_project, context);
				announceBeatFilterChanges(beatFilterStates(before), before.clips, m_project, context);
				if (context.unrecorded())
					announceHistory(context, false); // no undo step: the history stays as it was
				else if (action.empty())             // a transaction
					record(context.parameters().at("description").get<std::string>(), before, std::move(change),
						context, context.parameters().value("merge", std::string()));
				else
					record(finishesRender ? renderAction(m_applyingRender) : action, before, std::move(change), context,
						merge ? merge(context.parameters()) : std::string());
				publish();
				keepAutomationUserSettings(engine, context, automationSettings);
				announceWriting(context);
				announceAutomationValues(context);
				if (m_changeFollower)
					m_changeFollower(context);
				if (m_applyingRender != 0)
					endTrackRender(m_applyingRender, context);
				return result;
			});
	}

	void ProjectModel::setAutomationUserSettings(
		std::optional<bool> followsEvents, std::optional<AutomationWriteMode> writeMode, CommandContext* context)
	{
		AutomationUserSettings& settings = m_automationSettings;
		if (followsEvents.value_or(settings.followsEvents) == settings.followsEvents &&
			writeMode.value_or(settings.writeMode) == settings.writeMode)
			return;
		settings.followsEvents = followsEvents.value_or(settings.followsEvents);
		settings.writeMode = writeMode.value_or(settings.writeMode);
		if (context != nullptr)
			context->emit("automation.changed", automationSettingsJson());
	}

	void ProjectModel::keepAutomationUserSettings(
		Engine& engine, CommandContext& context, const AutomationUserSettings& before) const
	{
		// Only what changed: another GNUbase may have saved the other one since this one read the settings.
		Json changed = Json::object();
		if (m_automationSettings.followsEvents != before.followsEvents)
			changed["editing.automationFollowsEvents"] = m_automationSettings.followsEvents;
		if (m_automationSettings.writeMode != before.writeMode)
			changed["editing.automationWriteMode"] = automationWriteModeName(m_automationSettings.writeMode);
		if (changed.empty())
			return;
		try
		{
			engine.setSettings(context, changed);
		}
		catch (const settings::SettingsError& error)
		{
			// They act until GNUbase ends, though the settings file can't be written.
			logging::warning("The automation settings aren't kept: {}", error.what());
		}
	}

	void ProjectModel::setWorkspaces(ProjectWorkspaces workspaces)
	{
		if (toJson(workspaces) == toJson(m_project.workspaces))
			return;
		m_project.workspaces = std::move(workspaces);
		publish();
	}

	void ProjectModel::setMaxUndoSteps(size_t maxSteps, CommandContext* context)
	{
		if (m_history.maxSteps() == maxSteps)
			return;
		m_history.setMaxSteps(maxSteps);
		deleteUnfrozenFiles(false);
		if (context != nullptr)
			announceHistory(*context);
	}

	void ProjectModel::markDefaultQuickControlsPending(ObjectId track)
	{
		const auto found = m_project.trackById.find(track);
		if (found == m_project.trackById.end())
			return;
		const Channel* played = instrumentChannelOf(m_project, found->second);
		if (played == nullptr || played->instrument.empty() || processors::findBuiltin(played->instrument) != nullptr ||
			!isPluginId(played->instrument) ||
			m_project.pluginParameters.find(played->id) != m_project.pluginParameters.end())
			return;
		m_pendingDefaultQuickControls[track] = {played->id, played->instrument};
	}

	void ProjectModel::cancelDefaultQuickControls(ObjectId track)
	{
		m_pendingDefaultQuickControls.erase(track);
	}

	bool ProjectModel::resolvePendingDefaultQuickControls(Project& project, CommandContext& context)
	{
		if (m_pendingDefaultQuickControls.empty())
			return false;
		bool changed = false;
		for (auto pending = m_pendingDefaultQuickControls.begin(); pending != m_pendingDefaultQuickControls.end();)
		{
			const auto track = project.trackById.find(pending->first);
			const Channel* played =
				track == project.trackById.end() ? nullptr : instrumentChannelOf(project, track->second);
			if (played == nullptr || played->id != pending->second.channel ||
				played->instrument != pending->second.instrument)
			{
				pending = m_pendingDefaultQuickControls.erase(pending);
				continue;
			}
			if (project.pluginParameters.find(played->id) == project.pluginParameters.end())
			{
				++pending;
				continue;
			}
			const bool empty = std::all_of(track->second.quickControls.begin(), track->second.quickControls.end(),
				[](const std::optional<AutomationTarget>& slot) { return !slot.has_value(); });
			if (!empty)
			{
				pending = m_pendingDefaultQuickControls.erase(pending);
				continue;
			}
			if (assignDefaultQuickControls(*this, project, track->second))
			{
				context.emit("track.changed", {{"track", toJson(track->second)}});
				changed = true;
			}
			pending = m_pendingDefaultQuickControls.erase(pending);
		}
		return changed;
	}

	Json ProjectModel::runEdit(
		const std::string& command, Project& project, const Json& parameters, CommandContext& context)
	{
		const auto edit = m_edits.find(command);
		if (edit == m_edits.end())
			throw CommandError(command + " is not a document edit");
		if (const std::string problem = validate(parameters, edit->second.info.parameters); !problem.empty())
			throw CommandError(command + ": " + problem);
		const SharedParts parts = sharedPartsOf(project);
		CommandContext inner(parameters, &context);
		struct Running
		{
			int& count;
			explicit Running(int& running) : count(++running) {}
			~Running() { --count; }
			Running(const Running&) = delete;
			Running& operator=(const Running&) = delete;
			Running(Running&&) = delete;
			Running& operator=(Running&&) = delete;
		};
		const Running running(m_runningEdits);
		Json result = edit->second.handler(project, inner);
		if (const std::string problem = validate(result, edit->second.info.result, "result"); !problem.empty())
			throw CommandError(command + ": " + problem);
		syncSharedParts(parts, project, inner);
		return result;
	}

	void ProjectModel::addControl(
		Engine& engine, CommandInfo info, std::function<Json(CommandContext& context)> handler)
	{
		engine.registerCommand(std::move(info), std::move(handler));
	}

	void ProjectModel::record(std::string action, const Project& before, std::optional<ProjectChange> known,
		CommandContext& context, std::string merge)
	{
		const std::vector<HistoryStep>& steps = m_history.steps();
		if (!merge.empty() && !steps.empty() && m_history.position() == steps.size() && steps.back().merge == merge)
		{
			// The step joins the last one: what changed since before that one.
			Project start = before;
			apply(start, steps.back().change, Direction::Undo);
			ProjectChange change = difference(start, m_project);
			// Compose only format edits, excluding display choices made between the gesture's commands.
			change.timeFormatBefore = steps.back().change.timeFormatBefore;
			change.timeFormatAfter = steps.back().change.timeFormatAfter;
			if (before.setup.timeFormat != m_project.setup.timeFormat)
			{
				if (!change.timeFormatBefore)
					change.timeFormatBefore = before.setup.timeFormat;
				change.timeFormatAfter = m_project.setup.timeFormat;
			}
			if (change.timeFormatBefore == change.timeFormatAfter)
			{
				change.timeFormatBefore.reset();
				change.timeFormatAfter.reset();
			}
			// And only the step positions the gesture's commands moved, not the cursor moves between them.
			change.stepPositionBefore = steps.back().change.stepPositionBefore;
			change.stepPositionAfter = steps.back().change.stepPositionAfter;
			if (before.chordPads.stepPosition != m_project.chordPads.stepPosition)
			{
				if (!change.stepPositionBefore)
					change.stepPositionBefore = before.chordPads.stepPosition;
				change.stepPositionAfter = m_project.chordPads.stepPosition;
			}
			if (change.stepPositionBefore == change.stepPositionAfter)
			{
				change.stepPositionBefore.reset();
				change.stepPositionAfter.reset();
			}
			noteNewFiles(change, context.internal());
			if (change.empty())
			{
				m_history.removeLast();
				tieUnfrozenFiles(0);
			}
			else
			{
				HistoryStep& step = m_history.step(steps.size() - 1);
				step.change = std::move(change);
				step.mixer = mixerParameterChange(step.change);
				step.samplerTrack = samplerChange(step.change);
				step.movedTracks.insert(step.movedTracks.end(), m_movingTracks.begin(), m_movingTracks.end());
				step.renamedFiles.insert(step.renamedFiles.end(), m_renamedFiles.begin(), m_renamedFiles.end());
				tieUnfrozenFiles(step.id);
			}
			announceHistory(context, true);
			return;
		}
		ProjectChange change = known ? std::move(*known) : difference(before, m_project);
		noteNewFiles(change, context.internal());
		if (change.empty())
		{
			tieUnfrozenFiles(0);
			return;
		}
		HistoryStep step{std::move(action), now(), {}, std::move(change), std::move(merge)};
		step.mixer = mixerParameterChange(step.change);
		step.samplerTrack = samplerChange(step.change);
		step.movedTracks = m_movingTracks;
		step.renamedFiles = m_renamedFiles;
		m_history.record(std::move(step));
		tieUnfrozenFiles(steps.back().id);
		deleteUnfrozenFiles(false); // the steps it dropped may have been unfreezes that delete their files
		announceHistory(context, true);
	}

	void ProjectModel::announceHistory(CommandContext& context, bool step) const
	{
		const std::vector<HistoryStep>& steps = m_history.steps();
		const size_t position = m_history.position();
		Json data = {{"position", position}, {"steps", steps.size()},
			{"undo", position > 0 ? Json(steps[position - 1].action) : Json(nullptr)},
			{"redo", position < steps.size() ? Json(steps[position].action) : Json(nullptr)}};
		// Only where the events tell the whole change: not inside another command, which may announce more after it
		// (eventNames is empty there), nor for undo and redo, which put back what the steps recorded. Without
		// automation.touched: the last touched parameters are no part of the project, so a fader drag's steps stay
		// channel changes only.
		std::vector<std::string> events = step ? context.eventNames() : std::vector<std::string>();
		events.erase(std::remove(events.begin(), events.end(), "automation.touched"), events.end());
		if (!events.empty())
			data["events"] = events;
		context.emit("history.changed", std::move(data));
	}

	void ProjectModel::updateSoloNotes()
	{
		if (!m_soloNotesSource)
			return;
		auto soloNotes = m_soloNotesSource();
		auto soloParts = m_soloPartsSource ? m_soloPartsSource() : std::nullopt;
		auto trackLoops = m_trackLoopsSource ? m_trackLoopsSource() : std::vector<TrackLoop>();
		auto recordParts = m_recordPartsSource ? m_recordPartsSource() : std::vector<ObjectId>();
		if (soloNotes == m_project.soloNotes && soloParts == m_project.soloParts &&
			trackLoops == m_project.trackLoops && recordParts == m_project.recordParts)
			return;
		m_project.soloNotes = std::move(soloNotes);
		m_project.soloParts = std::move(soloParts);
		m_project.trackLoops = std::move(trackLoops);
		m_project.recordParts = std::move(recordParts);
		publishAsSaved();
	}

	void ProjectModel::setCycle(std::optional<std::pair<time::Samples, time::Samples>> cycle)
	{
		if (cycle == m_cycle)
			return;
		m_cycle = cycle;
		if (!m_project.trackLoops.empty())
			publishAsSaved();
	}

	void ProjectModel::publishAsSaved()
	{
		const bool saved = m_savedRevision == m_revision;
		const bool autoSaved = m_autoSavedRevision == m_revision;
		compileAndPublish();
		if (saved)
			m_savedRevision = m_revision;
		if (autoSaved)
			m_autoSavedRevision = m_revision;
	}

	void ProjectModel::publish()
	{
		showFollowed(nullptr); // an undo or a freeze can have changed the channels
		if (m_soloNotesSource)
			m_project.soloNotes = m_soloNotesSource();
		if (m_soloPartsSource)
			m_project.soloParts = m_soloPartsSource();
		if (m_trackLoopsSource)
			m_project.trackLoops = m_trackLoopsSource();
		if (m_recordPartsSource)
			m_project.recordParts = m_recordPartsSource();
		compileAndPublish();
	}

	void ProjectModel::compileAndPublish()
	{
		m_project.cycle = m_cycle;
		// A fader moved while the old audio drains still controls that audio. Its recorded curve stays intact.
		std::map<ObjectId, double> liveFaders;
		for (const auto& [id, pending] : m_pendingFaderWrites)
			if (const auto lane = m_project.automation.find(id); lane != m_project.automation.end())
				liveFaders.emplace(lane->second.track, pending.value);
		m_waitsForFaderWrites = !liveFaders.empty();
		m_snapshots.publish(compile(m_project, ++m_revision, &m_snapshots.latest(), m_openedRevision, {}, liveFaders));
		const RenderSnapshot& snapshot = m_snapshots.latest();
		const auto plays = [](const auto& each) { return !each.automation.empty(); };
		m_playsAutomation = !snapshot.faders.empty() ||
			std::any_of(snapshot.channels.begin(), snapshot.channels.end(), plays) ||
			std::any_of(snapshot.busses.begin(), snapshot.busses.end(), plays);
		if (m_extensionEditors)
			m_extensionEditors->sync(m_project, m_openedRevision);
	}

	Json ProjectModel::undoOrRedo(CommandContext& context, Direction direction, Only only)
	{
		const bool undo = direction == Direction::Undo;
		const auto steps = context.parameters().value("steps", int64_t{1});
		require(steps >= 1, "steps must be at least 1");
		const size_t position = m_history.position();
		const size_t available = undo ? position : m_history.steps().size() - position;
		require(available > 0, undo ? "nothing to undo" : "nothing to redo");
		require(static_cast<size_t>(steps) <= available,
			"only " + std::to_string(available) + (undo ? " steps can be undone" : " steps can be redone"));
		// A mixer's Undo and Redo move only steps that changed mixer parameters (pp. 443-444, 450), the sampler's the
		// sampler's (p. 730).
		if (only != Only::None)
			for (int64_t i = 0; i < steps; ++i)
			{
				const size_t index = undo ? position - 1 - static_cast<size_t>(i) : position + static_cast<size_t>(i);
				const HistoryStep& step = m_history.steps()[index];
				if (only == Only::Mixer)
				{
					require(step.mixer, "step " + std::to_string(index + 1) + " changed no mixer parameters");
				}
				else
				{
					// The sampler panel's own history keeps the last g_samplerHistorySteps steps (p. 730).
					// A step that changed no sampler settings has samplerTrack 0, which is no sampler track.
					const auto track = context.parameters().at("track").get<ObjectId>();
					require(track != 0 && step.samplerTrack == track,
						"step " + std::to_string(index + 1) + " changed no settings of that sampler track");
					require(index + g_samplerHistorySteps >= m_history.steps().size(),
						"the sampler's history keeps only its last " + std::to_string(g_samplerHistorySteps) +
							" steps");
				}
			}
		if (!m_trackRenders.empty())
		{
			Project candidate = m_project;
			std::vector<const ProjectChange*> changes;
			for (int64_t i = 0; i < steps; ++i)
			{
				const size_t index = undo ? m_history.position() - 1 - static_cast<size_t>(i)
										  : m_history.position() + static_cast<size_t>(i);
				for (const ObjectId track : m_history.steps()[index].movedTracks)
					checkRenderMove(track);
				const ProjectChange& change = m_history.steps()[index].change;
				apply(candidate, change, direction);
				changes.push_back(&change);
			}
			checkRenderLocks(candidate, changes);
		}

		const std::string timeFormat = m_project.setup.timeFormat;
		m_automationPasses.clear(); // a write pass belongs to the points it wrote, which undo and redo move
		m_pendingFaderWrites.clear();
		m_waitsForFaderWrites = false;
		announceWriting(context);
		// Only what announceWarpedEvents reads: a copy of the whole project made undo slow in large projects (#1266).
		Project before;
		before.sampleRate = m_project.sampleRate;
		before.tempo = m_project.tempo;
		before.media = m_project.media;
		before.clips = m_project.clips;
		before.audioEvents = m_project.audioEvents;
		const auto beatFilterBefore = beatFilterStates(m_project);
		const Json layout = trackLayoutJson(m_project);
		const Json visibility = trackVisibilityJson(m_project);
		for (int64_t i = 0; i < steps; ++i)
		{
			renameStepFiles(undo ? m_history.position() - 1 : m_history.position(), direction);
			const HistoryStep& step = undo ? m_history.undo() : m_history.redo();
			for (UnfrozenFile& file : m_unfrozenFiles)
				if (file.step == step.id)
					file.done = !undo;
			applyStep(m_history.step(undo ? m_history.position() : m_history.position() - 1), direction, context);
			announce(*this, m_project, step.change, direction, context);
		}
		announceWarpedEvents(before, m_project, context);
		announceBeatFilterChanges(beatFilterBefore, before.clips, m_project, context);
		followTimeFormat(m_project, timeFormat, context);
		followTrackFolders(m_project, context, visibility);
		// The project keeps the heights and fold states of removed tracks for undo: a track that comes back or goes
		// brings its own back or takes them away (#1131).
		if (Json now = trackLayoutJson(m_project); now != layout)
			context.emit("trackLayout.changed", std::move(now));
		announceHistory(context);
		publish();
		announceAutomationValues(context);
		if (m_changeFollower)
			m_changeFollower(context);
		return {{"position", m_history.position()}};
	}

	Json ProjectModel::transaction(Project& project, CommandContext& context)
	{
		const ObjectId activeBefore = project.activeMarkerTrack;
		Json results = Json::array();
		bool allUnchanged = true;
		const Json& commands = context.parameters().at("commands");
		for (size_t i = 0; i < commands.size(); ++i)
		{
			const std::string name = commands[i].at("command").get<std::string>();
			std::string where = "commands[";
			where += std::to_string(i);
			where += ']';
			const auto edit = m_edits.find(name);
			if (edit == m_edits.end())
			{
				std::string message = where;
				message += ": ";
				message += name;
				message += " can't be part of a transaction";
				throw CommandError(message);
			}
			const Json parameters = commands[i].value("parameters", Json::object());
			std::string prefix = where;
			prefix += " (";
			prefix += name;
			prefix += "): ";
			if (const std::string problem = validate(parameters, edit->second.info.parameters, where + ".parameters");
				!problem.empty())
				throw CommandError(prefix + problem);
			CommandContext inner(parameters, &context);
			try
			{
				// Each command's edit reaches the other shared copies before the next command runs, so that edits of
				// several copies of a group all stay and a command sees what an earlier one did to another copy. Only
				// shared parts and locked tracks are compared, so only they are copied, not every note of every part
				// (#426).
				const SharedParts parts = sharedPartsOf(project);
				const std::optional<Project> before =
					holdsLockedTrack(project) ? std::optional<Project>(lockedOf(project)) : std::nullopt;
				results.push_back(edit->second.handler(project, inner));
				syncSharedParts(parts, project, inner);
				if (before)
					requireLockedKept(*before, project);
			}
			catch (const std::exception& error)
			{
				throw CommandError(prefix + error.what());
			}
			allUnchanged = allUnchanged && inner.unchanged();
		}
		if (allUnchanged)
			context.markUnchanged(); // a transaction of only no-op commands changes nothing
		announceFinalMarkerTrack(project, activeBefore, context);
		return {{"results", results}};
	}

	Json ProjectModel::join(CommandContext& context)
	{
		const auto after = context.parameters().at("after").get<int64_t>();
		const std::vector<HistoryStep>& steps = m_history.steps();
		const size_t position = m_history.position();
		size_t first = position;
		while (first > 0 && static_cast<int64_t>(steps[first - 1].id) > after)
			--first;
		if (first == position)
			return {{"steps", 0}};
		// What changed since before the first of them.
		Project start = m_project;
		for (size_t i = position; i > first; --i)
			apply(start, steps[i - 1].change, Direction::Undo);
		ProjectChange change = difference(start, m_project);
		for (size_t i = first; i < position; ++i)
			for (const ObjectId id : steps[i].change.liveSettings)
				if (change.liveSettings.count(id) == 0)
					markLiveSettings(change, id, start, m_project);
		// The joined step keeps only explicit format edits, not the current display choice.
		change.timeFormatBefore.reset();
		change.timeFormatAfter.reset();
		for (size_t i = first; i < position; ++i)
			if (steps[i].change.timeFormatBefore)
			{
				if (!change.timeFormatBefore)
					change.timeFormatBefore = steps[i].change.timeFormatBefore;
				change.timeFormatAfter = steps[i].change.timeFormatAfter;
			}
		if (change.timeFormatBefore == change.timeFormatAfter)
		{
			change.timeFormatBefore.reset();
			change.timeFormatAfter.reset();
		}
		// And the step positions its steps moved, not the cursor moves between them.
		change.stepPositionBefore.reset();
		change.stepPositionAfter.reset();
		for (size_t i = first; i < position; ++i)
			if (steps[i].change.stepPositionBefore)
			{
				if (!change.stepPositionBefore)
					change.stepPositionBefore = steps[i].change.stepPositionBefore;
				change.stepPositionAfter = steps[i].change.stepPositionAfter;
			}
		if (change.stepPositionBefore == change.stepPositionAfter)
		{
			change.stepPositionBefore.reset();
			change.stepPositionAfter.reset();
		}
		std::optional<HistoryStep> joined;
		if (!change.empty())
		{
			joined =
				HistoryStep{context.parameters().at("action").get<std::string>(), now(), {}, std::move(change), {}};
			joined->mixer = mixerParameterChange(joined->change);
			joined->samplerTrack = samplerChange(joined->change);
		}
		if (joined)
			for (size_t i = first; i < position; ++i)
			{
				joined->movedTracks.insert(
					joined->movedTracks.end(), steps[i].movedTracks.begin(), steps[i].movedTracks.end());
				joined->renamedFiles.insert(
					joined->renamedFiles.end(), steps[i].renamedFiles.begin(), steps[i].renamedFiles.end());
			}
		// The joined step keeps the last one's id; its unfreezes are done in it, or undone if it changes nothing.
		for (UnfrozenFile& file : m_unfrozenFiles)
			for (size_t i = first; i < position; ++i)
				if (file.step == steps[i].id)
				{
					file.step = steps[position - 1].id;
					file.done = joined.has_value();
				}
		m_history.join(first, std::move(joined));
		announceHistory(context);
		return {{"steps", position - first}};
	}

	void ProjectModel::registerHistoryCommands(Engine& engine)
	{
		const Json stepsSchema = {
			{"type", "object"}, {"properties", {{"steps", {{"type", "integer"}}}}}, {"additionalProperties", false}};
		const Json samplerStepsSchema =
			objectSchema({{"track", {{"type", "integer"}}}, {"steps", {{"type", "integer"}}}}, {"track"});
		const Json positionResult = {
			{"type", "object"}, {"properties", {{"position", {{"type", "integer"}}}}}, {"required", {"position"}}};

		addControl(engine,
			{"history.get", 1,
				"The undo history: every step with its id (growing with each new step), action, time (UTC), details "
				"and "
				"whether it changed mixer parameters (mixer, what a mixer's History tab lists, reference manual pp. "
				"443-444, 450) or a sampler track's settings (sampler, p. 730, and samplerTrack, the track, 0 if "
				"none), the position (steps before it are "
				"done, the ones after it can be redone) and the "
				"maximum number of steps (0: no limit).",
				objectSchema({}), {{"type", "object"}}, true},
			[this](CommandContext&)
			{
				Json steps = Json::array();
				for (const HistoryStep& step : m_history.steps())
					steps.push_back({{"id", step.id}, {"action", step.action}, {"time", step.time},
						{"details", step.details}, {"mixer", step.mixer}, {"sampler", step.samplerTrack != 0},
						{"samplerTrack", step.samplerTrack}});
				return Json{{"position", m_history.position()}, {"maxSteps", m_history.maxSteps()}, {"steps", steps}};
			});
		addControl(engine,
			{"history.undo", 1, "Undoes the last step, or the given number of steps.", stepsSchema, positionResult,
				false},
			[this](CommandContext& context) { return undoOrRedo(context, Direction::Undo); });
		addControl(engine,
			{"history.redo", 1, "Redoes the next undone step, or the given number of steps.", stepsSchema,
				positionResult, false},
			[this](CommandContext& context) { return undoOrRedo(context, Direction::Redo); });
		addControl(engine,
			{"mixer.undo", 1,
				"Undoes the last step, or the given number of steps, if they all changed mixer parameters only (what "
				"a mixer's History tab lists, reference manual pp. 443-444, 450); refuses otherwise.",
				stepsSchema, positionResult, false},
			[this](CommandContext& context) { return undoOrRedo(context, Direction::Undo, Only::Mixer); });
		addControl(engine,
			{"mixer.redo", 1,
				"Redoes the next undone step, or the given number of steps, if they all changed mixer parameters only "
				"(what a mixer's History tab lists, reference manual pp. 443-444, 450); refuses otherwise.",
				stepsSchema, positionResult, false},
			[this](CommandContext& context) { return undoOrRedo(context, Direction::Redo, Only::Mixer); });
		addControl(engine,
			{"sampler.undo", 1,
				"Undoes the last step, or the given number of steps, if they all changed the sample or settings of "
				"the sampler track track only and are among the last 20 steps (the sampler panel's own edit history, "
				"reference manual p. 730); refuses otherwise, so a step of another track is never undone.",
				samplerStepsSchema, positionResult, false},
			[this](CommandContext& context) { return undoOrRedo(context, Direction::Undo, Only::Sampler); });
		addControl(engine,
			{"sampler.redo", 1,
				"Redoes the next undone step, or the given number of steps, if they all changed the sample or settings "
				"of the sampler track track only and are among the last 20 steps (the sampler panel's own edit "
				"history, reference manual p. 730); refuses otherwise, so a step of another track is never redone.",
				samplerStepsSchema, positionResult, false},
			[this](CommandContext& context) { return undoOrRedo(context, Direction::Redo, Only::Sampler); });
		addControl(engine,
			{"history.set", 1,
				"Sets the maximum number of undo steps (0: no limit), the user setting editing.maxUndoSteps and the "
				"preferences dialog's Maximum Undo Steps (reference manual p. 112). The oldest steps beyond it are "
				"dropped. A setting, so it stays when a new project starts.",
				objectSchema({{"maxSteps", {{"type", "integer"}, {"minimum", 0}, {"maximum", 100000}}}}, {"maxSteps"}),
				Json::object(), false},
			[this, &engine](CommandContext& context)
			{
				const auto maxSteps = context.parameters().at("maxSteps").get<int64_t>();
				require(maxSteps >= 0, "maxSteps must not be negative");
				if (engine.setting("editing.maxUndoSteps").get<int64_t>() != maxSteps)
					engine.setSettings(context, {{"editing.maxUndoSteps", maxSteps}});
				else
					announceHistory(context);
				return Json::object();
			});
		addControl(engine,
			{"history.describe", 1,
				"Sets the details of a history step, a note for the user. The step is given by its index (step) or by "
				"its id from history.get (id), which stays with it when the oldest steps go, so a client that "
				"follows ids describes the step it means whatever other clients did meanwhile; exactly one of them.",
				objectSchema(
					{{"step", {{"type", "integer"}}}, {"id", {{"type", "integer"}}}, {"details", {{"type", "string"}}}},
					{"details"}),
				Json::object(), false},
			[this](CommandContext& context)
			{
				const Json& parameters = context.parameters();
				require(parameters.contains("step") != parameters.contains("id"), "give either step or id");
				size_t index = 0;
				if (parameters.contains("id"))
				{
					const auto id = parameters.at("id").get<int64_t>();
					const auto& steps = m_history.steps();
					const auto found = std::find_if(steps.begin(), steps.end(),
						[id](const HistoryStep& step) { return static_cast<int64_t>(step.id) == id; });
					require(found != steps.end(), "id is not the id of a step");
					index = static_cast<size_t>(found - steps.begin());
				}
				else
				{
					const auto step = parameters.at("step").get<int64_t>();
					requireRange(step, 0, static_cast<int64_t>(m_history.steps().size()) - 1, "step");
					index = static_cast<size_t>(step);
				}
				m_history.step(index).details = parameters.at("details").get<std::string>();
				announceHistory(context);
				return Json::object();
			});

		addControl(engine,
			{"history.join", 1,
				"Joins the done steps whose id is greater than after (an id from history.get) into one undo step named "
				"action, so that a client's several commands, such as a user script's, are undone and redone at once. "
				"Steps that end where they started leave none. Returns how many steps were joined.",
				objectSchema({{"after", {{"type", "integer"}}}, {"action", {{"type", "string"}}}}, {"after", "action"}),
				{{"type", "object"}, {"properties", {{"steps", {{"type", "integer"}}}}}, {"required", {"steps"}}},
				false},
			[this](CommandContext& context) { return join(context); });

		const Json command =
			objectSchema({{"command", {{"type", "string"}}}, {"parameters", {{"type", "object"}}}}, {"command"});
		add(engine,
			{"history.transaction", 1,
				"Runs document commands in order as one undo step named description. If one fails, none of them "
				"changes the project. Returns each command's result. With a merge key, a transaction joins the last "
				"step instead when that step is a transaction with the same key and nothing was undone since: a "
				"gesture such as a fader drag, sent as a transaction per step with a key of its own, is one undo step "
				"(none if it ends where it started).",
				objectSchema({{"description", {{"type", "string"}}}, {"commands", arraySchema(command)},
								 {"merge", {{"type", "string"}}}},
					{"description", "commands"}),
				{{"type", "object"}, {"properties", {{"results", {{"type", "array"}}}}}, {"required", {"results"}}},
				false},
			[this](Project& project, CommandContext& context) { return transaction(project, context); });
	}

	void ProjectModel::registerCommands(Engine& engine, Jobs& jobs)
	{
		const Json idSchema = {{"type", "integer"}};
		const Json integerSchema = {{"type", "integer"}};
		const Json numberSchema = {{"type", "number"}};
		const Json stringSchema = {{"type", "string"}};
		const Json booleanSchema = {{"type", "boolean"}};
		const Json positionSchema = {{"type", {"integer", "string"}}}; // ticks or samples, or "cursor"
		const Json noResult = Json::object();
		const Json trackTypes = enumSchema({"audio", "instrument", "rackInstrument", "midi", "folder", "group",
			"effect", "marker", "ruler", "tempo", "signature", "vca", "arranger", "transpose", "chord", "video"});
		const Json timeBases = enumSchema({"musical", "linear"});
		const Json eventTypes = enumSchema({"midiPart", "pattern"}); // a track's Event Type (#1122)
		const Json timeFormats =
			enumSchema(std::vector<std::string>(g_rulerTimeFormats.begin(), g_rulerTimeFormats.end()));
		const Json formats = enumSchema(formatNames());
		const Json color = {{"type", {"string", "null"}}};
		const Json laneSchema = {{"type", "integer"}, {"minimum", 0}, {"maximum", 1000}};

		// channel.set and track.add check a plugin instrument id against these (#73).
		const plugins::PluginManager& manager = engine.pluginManager();
		const plugins::HostManager& hosts = engine.pluginHosts();

		const Json clipWithDefinitionTempo = {{"type", "object"},
			{"properties",
				{{"definitionTempo",
					{{"type", "number"},
						{"description",
							"The clip's definition tempo in BPM: its own, or without one the project's at "
							"the start of the first event that plays it on the active track versions, or on an "
							"inactive version."}}}}}};
		const Json sideChainInputsSchema =
			arraySchema(objectSchema({{"slot", idSchema}, {"inputs", arraySchema(stringSchema)}}, {"slot", "inputs"}));
		const Json projectResultSchema = {{"type", "object"},
			{"properties",
				{{"clips", {{"type", "array"}, {"items", clipWithDefinitionTempo}}},
					{"sideChainInputs", sideChainInputsSchema}}}};
		add(engine,
			{"project.get", 1,
				"The whole project: busses, tracks in order, channels, media, clips, events and parts. Each MIDI part "
				"and audio event has rootKeyTranspose too, the semitones that the project root key transposes it by "
				"(-5 to 6; 0 for an independent one and unless both have a root key). Each audio event of a warped "
				"clip has "
				"playedLength, the project samples from its start to where it ends through the warp, and fadeRoom, "
				"the frames its fades may take together; audioEvent.changed announces them when they change. Each "
				"clip has definitionTempo too, its definition tempo in BPM: its own, or without one the project's at "
				"the start of the first event that plays it on the active track versions, or on an inactive version. "
				"Each marker has positionSamples and endSamples too, its position and, for a cycle marker, its end in "
				"the project's samples (null for position markers), as marker.list gives them. sideChainInputs, absent "
				"when empty, has the loaded plugins with several side-chain inputs: each one's slot (a hosted "
				"instrument's is its "
				"channel's id) and the names of its inputs, in the order of sideChainInput (channel.set); "
				"plugin.sideChainInputsChanged tells when they change.",
				objectSchema({}), projectResultSchema, true},
			[this](Project& project, CommandContext&)
			{
				Json json = toJson(project);
				// Derived, so not in the project file.
				const std::map<ObjectId, double> clipTempos = definitionTempos(project);
				for (Json& clip : json.at("clips"))
				{
					const auto found = clipTempos.find(clip.at("id").get<ObjectId>());
					if (found != clipTempos.end())
						clip["definitionTempo"] = found->second;
				}
				for (Json& part : json.at("midiParts"))
					if (const auto found = project.midiParts.find(part.at("id").get<ObjectId>());
						found != project.midiParts.end())
						part["rootKeyTranspose"] = rootKeyTranspose(project, found->second);
				for (Json& event : json.at("audioEvents"))
					if (const auto found = project.audioEvents.find(event.at("id").get<ObjectId>());
						found != project.audioEvents.end())
					{
						event["rootKeyTranspose"] = rootKeyTranspose(project, found->second);
						addWarpedLengths(event, project, found->second);
					}
				for (Json& marker : json.at("markers"))
					if (const auto found = project.markers.find(marker.at("id").get<ObjectId>());
						found != project.markers.end())
					{
						marker["positionSamples"] =
							time::toSamples(found->second.position, project.tempo, project.sampleRate);
						marker["endSamples"] = found->second.type == MarkerType::Cycle
							? Json(time::toSamples(found->second.end, project.tempo, project.sampleRate))
							: Json(nullptr);
					}
				const auto addInputs = [this, &json](ObjectId slot)
				{
					const std::vector<plugin::AudioPortInfo> ports =
						m_slotSideChainInputs ? m_slotSideChainInputs(slot) : std::vector<plugin::AudioPortInfo>{};
					if (ports.size() < 2)
						return;
					Json names = Json::array();
					for (const plugin::AudioPortInfo& port : ports)
						names.push_back(port.name);
					json["sideChainInputs"].push_back({{"slot", slot}, {"inputs", std::move(names)}});
				};
				for (const auto& [id, slot] : project.slots)
					addInputs(id);
				for (const auto& [id, channel] : project.channels)
					if (isPluginId(channel.instrument))
						addInputs(id);
				return json;
			});
		add(engine,
			{"graph.get", 1,
				"The project's audio processing graph: its nodes (busses, then channels in track order, then for each "
				"channel with plugin slots a channelSource node with what plays on the channel, a pluginSlot node per "
				"slot before the fader and, after the channel's node, one per slot after the fader; a top-level bus "
				"with "
				"plugin slots has a busSource node, its pluginSlot nodes with a busFader node before the first after "
				"the fader, and its own node last; and while channels "
				"listen a listen node per listening channel, which receives the channel's output and glides it in and "
				"out, and a listenBus node that receives the listen nodes) with the nodes they receive audio and "
				"events "
				"from, the nodes a side-chain input receives from, listed apart by input, and the order they are "
				"processed in. object is the bus, channel or slot id.",
				objectSchema({}), {{"type", "object"}}, true},
			[this](Project&, CommandContext&) { return graphToJson(graph::describe(m_snapshots.latest())); });
		Json saveJob = Jobs::schema();
		saveJob["type"] = {"object", "null"};
		addControl(engine,
			{"project.save", 1,
				"Saves the project as a DAWproject file: as path, which is then the project's file (save as), or "
				"without path to the project's file (save). Hosted plugins are asked for their state, so that the file "
				"has what was changed in their editors; one that failed keeps the state it had last. So does one that "
				"runs but doesn't tell its state within 10 seconds: the result lists the slots of these, a hosted "
				"instrument's by its channel's id (outdatedPlugins), and with any the project stays modified and due "
				"for an auto save, so that the next save gets what the file may lack. "
				"Media files, frozen tracks' freeze files and track "
				"pictures are copied into it unless embedMedia is false; then the file refers to them where they are, "
				"relative to itself if they are in its folder. A media or freeze file that is missing is referred to "
				"by its absolute path, so that the file has no copy of it: the result lists them (missing); without "
				"embedMedia only if the save replaces a file with copies of media in it. A media file "
				"that a sample editor edit or offline processing replaced on a clip, and that no clip uses any more, "
				"is "
				"left out of the file and of the copies below. A missing "
				"picture is referred to where it was (by its absolute path while embedding) and isn't listed in "
				"missing. The file becomes the first of the recent "
				"projects (project.recent). The files a project records, converts on import, renders, flattens and "
				"freezes while it has no file go into one folder outside any project, or into the folder project.new "
				"made it in; the save after that copies "
				"those still in it, unless its file is in that folder, and without embedMedia also the samples that "
				"loaded track presets extracted into the settings folder, "
				"into the project's media and Freeze folders as a job, returned as job (null "
				"without one, and while an earlier save's copies still run) with the result media.prepareArchive's "
				"job has, and points the media and frozen tracks at the copies as an undo step of its own. Without "
				"embedMedia, the job then points the saved file at the copies too (project.saved again), and the "
				"project counts as saved if nothing else changed meanwhile. A file whose GNUbase data "
				"project.load couldn't read isn't lost: the first save over it keeps a copy of it next to it, named "
				"\"<name> original\", and returns the copy's path as original (null otherwise); without the copy the "
				"save fails.",
				objectSchema({{"path", stringSchema}, {"embedMedia", booleanSchema}}),
				objectSchema({{"missing", {{"type", "array"}, {"items", stringSchema}}},
								 {"outdatedPlugins", {{"type", "array"}, {"items", integerSchema}}}, {"job", saveJob},
								 {"original", {{"type", {"string", "null"}}}}},
					{"missing", "outdatedPlugins", "job", "original"}),
				false},
			[this, &jobs](CommandContext& context)
			{
				const Json& parameters = context.parameters();
				const bool embedMedia = parameters.value("embedMedia", true);
				require(
					parameters.contains("path") || !m_file.empty(), "the project has no file yet: save it with a path");
				std::vector<ObjectId> outdated;
				std::string original;
				const std::vector<std::string> missing =
					writeProject(parameters.value("path", m_file), embedMedia, outdated, original, context);
				return Json{{"missing", missing}, {"outdatedPlugins", outdated},
					{"job", startGathering(jobs, embedMedia)},
					{"original", original.empty() ? Json() : Json(original)}};
			});
		addControl(engine,
			{"project.load", 1,
				"Replaces the project with a DAWproject file and clears the undo history. Media files embedded in "
				"it are extracted to mediaFolder, by default the folder <name> media next to it, "
				"named after the file as its versions are (see project.saveNewVersion): Song media for Song.dawproject "
				"and Song.dawproject., Mix v2.1 media for Mix v2.1. With "
				"revision, it loads only if the project is still at that revision (see project.revision), and fails "
				"otherwise, so that no change made meanwhile is lost. An auto save (see project.autoSave) opens "
				"without a file and with unsaved changes, and isn't a recent project. A sample rate outside the "
				"supported range is clamped to the nearest bound, keeping GNUbase-only data. Linear positions keep "
				"their time within the project bounds; with a non-positive rate sample counts stay unchanged. If "
				"clips' files were renamed since the project it replaces was saved, they get their saved names back, "
				"and it is refused while an export, a render or a backup reads that project's files, while a job "
				"such as clip.process, an import or a conversion writes files, and while a recording runs. Returns "
				"warnings, an array of messages about what couldn't be loaded as it was saved, such as repairs (empty "
				"when nothing had to change); project.reset and project.location have them too. If GNUbase's own data "
				"in the file is damaged, of an unknown format or older than its project.xml, which another "
				"application changed, the project comes from project.xml alone: a warning says why, and the next "
				"project.save keeps a copy of the file.",
				objectSchema(
					{{"path", stringSchema}, {"mediaFolder", stringSchema}, {"revision", integerSchema}}, {"path"}),
				objectSchema({{"warnings", {{"type", "array"}, {"items", stringSchema}}}}, {"warnings"}), false},
			[this](CommandContext& context)
			{
				const Json& parameters = context.parameters();
				if (parameters.contains("revision"))
					require(parameters.at("revision").get<uint64_t>() == m_revision,
						"the project changed after revision " +
							std::to_string(parameters.at("revision").get<uint64_t>()));
				const std::string path = parameters.at("path").get<std::string>();
				const std::filesystem::path file = std::filesystem::u8path(path);
				const std::string folder = parameters.value("mediaFolder", extractedMediaFolderFor(file).u8string());
				Project project;
				std::vector<std::string> warnings;
				bool unread = false;
				try
				{
					project = loadDawProject(path, folder, true, &warnings, &unread);
				}
				catch (const std::exception& error)
				{
					throw CommandError(error.what());
				}
				std::optional<DawProjectPreview> preview;
				try
				{
					preview = readDawProjectPreview(path);
				}
				catch (const std::exception& error)
				{
					logging::warning("The preview of {} isn't read: {}", path, error.what());
				}
				opened(std::move(project), std::filesystem::absolute(file).u8string(), context, {}, warnings, unread);
				m_preview = std::move(preview);
				return Json{{"warnings", m_loadWarnings}};
			});
		addControl(engine,
			{"project.new", 1,
				"Replaces the project with an empty one that has the last used bus configuration (see "
				"audio.lastBusConfiguration), or the busses of the user's bus presets named Default (see "
				"bus.savePreset), which win over it, the color set editing.defaultColors and the CC Automation Setup "
				"settings editing.defaultCcAutomation, or with template, a copy "
				"of the project template of that name (see project.templates), and clears the undo history. The "
				"busses of the project it replaces become the last used bus configuration, also with a template. The "
				"new project has no file until it is saved. folder is its project folder, which is made if it isn't "
				"there: recordings, imports, renders and freeze files go into it from the start, before the project is "
				"saved, and project.close can delete them; without it they go into the user settings' folder until "
				"the project is saved. What couldn't be loaded from a template as it was saved is in the warnings of "
				"project.reset and project.location, as for project.load. Empty projects copy the user's per-signature "
				"click "
				"pattern defaults (metronome.setDefaultPattern). Refused while a job reads or writes files or a "
				"recording runs, as project.load is.",
				objectSchema({{"template", stringSchema}, {"folder", stringSchema}}), noResult, false},
			[this, &engine](CommandContext& context)
			{
				std::filesystem::path folder;
				if (const std::string given = context.parameters().value("folder", std::string()); !given.empty())
				{
					folder = std::filesystem::absolute(std::filesystem::u8path(given)).lexically_normal();
					std::error_code error;
					std::filesystem::create_directories(folder, error);
					require(!error, "the project folder " + given + " can't be made: " + error.message());
				}
				// The busses of the project this one replaces are the last used configuration (reference manual p. 44):
				// a new empty project gets them unless a Default preset says otherwise, and they hold after a restart.
				// A New from a template keeps them too, though the template's own busses are what it opens.
				const Json configuration = busConfiguration(m_project);
				try
				{
					engine.modifySetting(context, "audio.lastBusConfiguration",
						[&configuration](const Json&) { return Json(configuration); });
				}
				catch (const settings::SettingsError& error)
				{
					// A new project is worth more than the record of its busses: it goes ahead anyway.
					logging::warning("The last used bus configuration isn't kept: {}", error.what());
				}
				if (context.parameters().contains("template"))
				{
					std::vector<std::string> warnings;
					Project project = loadTemplate(context.parameters().at("template").get<std::string>(), warnings);
					opened(std::move(project), {}, context, folder, warnings);
					return Json::object();
				}
				Project project = newProject();
				project.metronome.patterns = metronome::patternDefaults(context.call("metronome.patternLibrary"));
				// The user's default color set (editing.defaultColors), else the factory set.
				if (const Json colors = context.call("settings.get", {{"key", "editing.defaultColors"}}).at("value");
					!colors.empty())
					project.colors = colorsFromJson(colors);
				// A default that doesn't work, e.g. edited by hand, leaves the factory settings.
				try
				{
					project.ccAutomation = ccAutomationSettingsFrom(
						context.call("settings.get", {{"key", "editing.defaultCcAutomation"}}).at("value"));
				}
				catch (const std::exception& error)
				{
					logging::warning("The CC automation default isn't applied: {}", error.what());
				}
				for (const BusDirection direction : {BusDirection::Input, BusDirection::Output})
				{
					const Json presets = userPresets(direction, context);
					if (!presets.contains("Default"))
					{
						applyBusConfiguration(project, direction, configuration);
						continue;
					}
					// A preset that doesn't work, e.g. edited by hand, leaves the standard busses.
					Project withPreset = project;
					try
					{
						applyPreset(withPreset, direction, presets.at("Default"));
						project = std::move(withPreset);
					}
					catch (const CommandError& error)
					{
						logging::warning(
							"The {} bus preset Default isn't applied: {}", directionName(direction), error.what());
					}
				}
				opened(std::move(project), {}, context, folder);
				return Json::object();
			});
		const Json colorSet =
			arraySchema(objectSchema({{"name", stringSchema}, {"color", stringSchema}}, {"name", "color"}));
		add(engine,
			{"project.set", 1,
				"Changes the project's name, sample rate (8000 to 768000 Hz), stereo pan law or maximum volume, or "
				"the other settings of the project setup. Linear positions keep their time at a new sample rate; "
				"media files keep theirs (see media.conform). panLaw is how much a mono channel panned to the center "
				"is turned down on each side: 0dB, -3dB (the default), -4.5dB, -6dB or equalPower (-3.01 dB, the "
				"power stays the same wherever it is panned); the side panned toward is always at 0 dB. maxVolume is "
				"the top of the faders, 6 (the default) or 12 dB; the faders of channels and busses, send, cue send "
				"and side-chain levels and volume and send level automation above a lower maximum come down to it. "
				"tempo (1 to 999 BPM) and signature {numerator 1 to 99, denominator "
				"1, 2, 4, 8 or 16} are the project's first tempo and time signature, as the transport bar sets them: "
				"the fixed tempo, or in tempo track mode the tempo track's first event; later changes stay, and "
				"musical positions keep their ticks. tempoTrackActive switches between fixed tempo mode (false, a "
				"new project's) and tempo track mode, in which the project plays the tempo track's events "
				"(tempo.add); each mode keeps its tempo while the other is in use (emits tempo.changed). colors is "
				"the project's color set, which track and event colors are picked from: at least one {name, color "
				"(#rrggbb)}, in order. recordFileType (wav, the default, broadcastWav, aiff or flac) and "
				"recordBitDepth (int16, int24, the default, int32, float32 or float64) are what recording writes: "
				"AIFF only integers, FLAC 16 or 24 bit, 64 bit float only Wave. frameRate is the timecode's (default "
				"25). startTime (seconds, under 24 hours) is the time shown at the project start, length (seconds, "
				"up to 24 hours, default 600) how long the project is, barOffset (-9999 to 9999) is added to the bar "
				"numbers shown, and timeFormat is the primary time format of rulers and position displays. A new "
				"timeFormat, also by undo or redo, is the snap settings' format too (see snap.set; emits "
				"snap.changed). hmtType is Hermode tuning's type for MIDI notes: none (the default), reference (pure "
				"3/5), classic (pure 3/5 equalized), popJazz (3/5/7) or baroque (3/5 adaptive); hmtDepth is its "
				"overall degree of retuning, 0 to 100 percent (default 100). rootKey is the Project Root Key (\"\" for "
				"none, C, C# and so on to B): MIDI parts "
				"with a root key of their own that follow global transpose play transposed to it, the nearer way "
				"(midiPart.set rootKey and globalTranspose; transpose.assignRootKey).",
				objectSchema({{"name", stringSchema},
					{"sampleRate",
						{{"type", "number"}, {"minimum", g_lowestSampleRate}, {"maximum", g_highestSampleRate}}},
					{"panLaw", enumSchema(panLawNames())}, {"maxVolume", numberSchema}, {"tempo", numberSchema},
					{"tempoTrackActive", booleanSchema}, {"colors", colorSet},
					{"signature",
						objectSchema({{"numerator", {{"type", "integer"}}}, {"denominator", {{"type", "integer"}}}},
							{"numerator", "denominator"})},
					{"recordFileType",
						enumSchema(std::vector<std::string>(g_recordFileTypes.begin(), g_recordFileTypes.end()))},
					{"recordBitDepth",
						enumSchema(std::vector<std::string>(g_recordBitDepths.begin(), g_recordBitDepths.end()))},
					{"frameRate", enumSchema(time::frameRateNames())}, {"startTime", numberSchema},
					{"length", numberSchema}, {"barOffset", integerSchema}, {"timeFormat", timeFormats},
					{"hmtType", enumSchema(std::vector<std::string>(midi::g_hmtTypes.begin(), midi::g_hmtTypes.end()))},
					{"hmtDepth", {{"type", "integer"}, {"minimum", 0}, {"maximum", midi::g_hmtMaxDepth}}},
					{"rootKey", enumSchema(rootKeyNames())}}),
				noResult, false},
			setProject);
		addControl(engine,
			{"project.setTimeFormat", 1,
				"Selects the project's primary time format from a ruler or transport display. Saved with the project, "
				"but a display choice is not an undo step. Project Setup changes made with project.set remain "
				"undoable. The snap grid follows the format.",
				objectSchema({{"timeFormat", timeFormats}}, {"timeFormat"}), noResult, false},
			[this](CommandContext& context)
			{
				const std::string before = m_project.setup.timeFormat;
				m_project.setup.timeFormat = context.parameters().at("timeFormat").get<std::string>();
				if (m_project.setup.timeFormat == before)
					return Json::object();
				followTimeFormat(m_project, before, context);
				context.emit("project.changed", projectSettingsJson(m_project));
				publish();
				return Json::object();
			});
		add(engine,
			{"project.factoryColors", 1,
				"The factory color set, which new projects have: each color's name and color (#rrggbb). The project "
				"colors setup dialog resets colors to it.",
				objectSchema(Json::object()), objectSchema({{"colors", colorSet}}, {"colors"}), true},
			[](Project&, CommandContext&) { return Json{{"colors", toJson(factoryColors())}}; });

		const Json directions = enumSchema({"input", "output"});
		const Json portNames = arraySchema(stringSchema);
		const Json inputChannelSchema = {{"type", {"integer", "null"}}, {"minimum", 0}, {"maximum", 7}};
		const Json presetName =
			objectSchema({{"direction", directions}, {"name", stringSchema}}, {"direction", "name"});
		add(engine,
			{"bus.add", 1,
				"Adds an input or output bus. format is its speaker arrangement (default stereo): mono, stereo, or a "
				"surround format with a fixed speaker order, e.g. 5.1 as L R C LFE Ls Rs. channels (1 to 8) picks "
				"mono, stereo, LRC, quadro, 5.0, 5.1, 7.0 or 7.1 instead. Without a name it is named after its format "
				"and direction, e.g. \"Stereo In 2\". ports: the device port of each channel by name (see "
				"audio.ports), an empty name for none; without ports the bus takes consecutive device ports in bus "
				"order. A port can serve several busses. The first output bus becomes the main mix. A child bus "
				"routes to some channels of its parent: a top-level bus of the same direction, or a group/effect "
				"channel (output direction), with more channels. direction may be left out. parentChannels are the "
				"parent's channel indices, one per child channel, by default the speakers both formats have. "
				"The bus returned names its channels' speakers in speakers. "
				"A child has no ports of its own; a group/effect child enters before its parent's processing. "
				"Group/effect children are destinations for outputs and sends. A top-level bus has insert slots "
				"(plugin.insert).",
				objectSchema({{"direction", directions}, {"name", stringSchema}, {"format", formats},
					{"channels", integerSchema}, {"ports", portNames}, {"parent", idSchema},
					{"parentChannels", arraySchema(integerSchema)}}),
				resultSchema({"bus"}), false},
			addBus);
		const std::array<Json, 4> sections = sectionSchemas();
		// The panner window's speaker states (reference manual p. 829), by speaker name ("L", "LFE", "ACN0" and so
		// on): each speaker's solo, mute and disabled, of which only the given flags change. Not automatable.
		const Json speakersSchema = {{"type", "object"},
			{"additionalProperties",
				objectSchema({{"solo", booleanSchema}, {"mute", booleanSchema}, {"disabled", booleanSchema}})},
			{"description",
				"The destination speakers' solo, mute and disable, keyed by speaker name; only the flags given "
				"change. Not automatable."}};
		Json pannerSurroundFields = Json::object();
		for (const processors::ParameterInfo& info : stripParameters())
		{
			const size_t index = surroundFieldIndex(info.id);
			if (!isSurroundPan(info.id) || index >= g_pannerFieldCount)
				continue;
			const SurroundField& field = g_surroundFields[index];
			pannerSurroundFields[field.key] = field.flag
				? booleanSchema
				: Json{{"type", "number"}, {"minimum", info.minimum}, {"maximum", info.maximum}};
		}
		const Json pannerSurroundSchema = objectSchema(std::move(pannerSurroundFields));
		// The format converter's settings (#188, reference manual pp. 834-835): the levels of the channels a downmix
		// folds, the solo and mute states of its input and output channels, and its solo buttons, listens, low-pass
		// and Lt/Rt encoding.
		const Json converterStatesSchema =
			objectSchema({{"solo", arraySchema(stringSchema)}, {"mute", arraySchema(stringSchema)}});
		const Json converterLevel = {{"type", "number"}, {"minimum", -144.0}, {"maximum", 12.0}};
		const Json converterSchema = objectSchema(
			{{"centerLevel", converterLevel}, {"lfeLevel", converterLevel}, {"surroundLevel", converterLevel},
				{"sideLevel", converterLevel}, {"topLevel", converterLevel}, {"gain", converterLevel},
				{"inputs", converterStatesSchema}, {"outputs", converterStatesSchema}, {"soloFront", booleanSchema},
				{"soloSurround", booleanSchema}, {"soloSide", booleanSchema}, {"soloTop", booleanSchema},
				{"soloLfe", booleanSchema}, {"listenToCenter", booleanSchema}, {"listenSurroundFront", booleanSchema},
				{"lfeLowPass", booleanSchema}, {"ltRt", booleanSchema}, {"ltRtPhaseShift", booleanSchema}});
		const Json sendsSchema = arraySchema(
			objectSchema({{"send", integerSchema}, {"destination", idSchema}, {"on", booleanSchema},
							 {"sideChainInput", integerSchema}, {"level", numberSchema}, {"preFader", booleanSchema},
							 {"pan", numberSchema}, {"panLeft", numberSchema}, {"panRight", numberSchema},
							 {"linkPan", booleanSchema}, {"panner", enumSchema({"balance", "combined"})},
							 {"surround", pannerSurroundSchema}, {"speakerStates", speakersSchema}},
				{"send"}));
		const Json hardwareRouting = objectSchema({{"summing", booleanSchema},
			{"routes",
				arraySchema(objectSchema({{"slot", {{"type", "integer"}, {"minimum", 1}, {"maximum", 8}}},
											 {"format", {{"type", "string"}, {"enum", formatNames()}}},
											 {"ports", portNames}, {"active", booleanSchema}},
					{"slot"}))}});
		add(engine,
			{"bus.set", 1,
				"Renames a bus, changes its ports (as in bus.add; [] for consecutive ports in bus order), its volume "
				"(the fader, in dB, clamped from -144 to the project's maximum volume) or makes it the main mix "
				"(mainMix: true), the output bus new channels are routed to and that is monitored. "
				"Changes its pre, eq and strip sections as in channel.set; processing precedes the fader. "
				"writeAutomation is the bus's Write Automation (W): while it is on, its volume, every section "
				"parameter, every parameter of the plugins in its slots and every switch of directRouting writes "
				"while playback runs as the lane's write does, one without a "
				"lane gets one, reading, at its first write, and turning it on turns reading on for the bus's lanes; "
				"the lanes are automationLane.add's bus lanes. released says the control was released, as in "
				"channel.set, and with held false (default true) a change comes from a control that can't tell when "
				"it is let go, as parameter.set's held has it. "
				"A top-level output bus also accepts directRouting: summing and partial routes (slot 1-8, format, "
				"ports, active). Slot 1 mirrors its existing ports and format; other slots map hardware outputs "
				"after the bus fader, with format conversion. [] clears an extra mapping. Activating a slot switches "
				"to it unless summing; leaving summing keeps the lowest active slot, or slot 1 if none. "
				"preFaderSlots says how many of a top-level bus's insert slots (plugin.insert), from the top, are "
				"before its fader, as in channel.set. "
				"Input bus processing is printed into recordings while graph capture has room; overflowing inputs "
				"record their device ports without bus processing. Enabling the limiter adds 1 ms of look-ahead "
				"latency.",
				objectSchema(
					{{"bus", idSchema}, {"name", stringSchema}, {"ports", portNames}, {"mainMix", booleanSchema},
						{"volume", numberSchema}, {"pre", sections[0]}, {"eq", sections[1]}, {"strip", sections[2]},
						{"directRouting", hardwareRouting}, {"writeAutomation", booleanSchema},
						{"released", booleanSchema}, {"held", booleanSchema}, {"preFaderSlots", integerSchema}},
					{"bus"}),
				resultSchema({"bus"}), false},
			[this](Project& project, CommandContext& context)
			{
				const Json& parameters = context.parameters();
				const ObjectId id = parameters.at("bus").get<ObjectId>();
				const Bus& before = findBus(project, id);
				const ChannelSections sections = before.sections;
				const uint8_t actives = before.directRouting.actives;
				const Bus beforeBus = before;
				Json result = setBus(project, context);
				// A section parameter or the volume changed while playback runs is written as a point of its lane's
				// write pass, as channel.set does, and the control released ends the pass in touch mode (#2339).
				writeChangedBusAutomation(project, context, parameters, beforeBus, sections, actives);
				if (parameters.value("released", false))
					releaseChangedBusAutomation(project, context, parameters);
				// Write turned off punches out the passes it wrote.
				if (!findBus(project, id).writeAutomation)
					for (const auto& [laneId, lane] : project.automation)
						if (lane.bus == id && !lane.write)
							endPassOfLane(project, context, laneId);
				return result;
			});
		add(engine,
			{"bus.remove", 1,
				"Removes a bus with its insert slots, and its child busses; channels connected to them are "
				"disconnected. Removing the main "
				"mix "
				"makes the next output bus the main mix.",
				objectSchema({{"bus", idSchema}}, {"bus"}), noResult, false},
			removeBus);
		add(engine,
			{"bus.rename", 1,
				"Renames several busses with an incrementing number or letter: name ends in a number (\"Out 1\", "
				"\"Out 01\") or in a space and a capital letter (\"Bus A\", up to Z). The first bus given gets the "
				"name "
				"as given, the others follow in bus order from there, continuing from the top.",
				objectSchema({{"busses", arraySchema(idSchema)}, {"name", stringSchema}}, {"busses", "name"}),
				{{"type", "object"}, {"properties", {{"busses", {{"type", "array"}}}}}, {"required", {"busses"}}},
				false},
			renameBusses);
		add(engine,
			{"bus.remapPorts", 1,
				"Re-routes ports, e.g. missing ones (see audio.ports) after opening a project made on other hardware: "
				"ports maps port names to the names that replace them in every bus of the direction and, for output, "
				"in every cue mix. Returns the busses and the cue mixes that changed.",
				objectSchema({{"direction", directions},
								 {"ports", {{"type", "object"}, {"additionalProperties", stringSchema}}}},
					{"direction", "ports"}),
				{{"type", "object"},
					{"properties", {{"busses", {{"type", "array"}}}, {"cueMixes", {{"type", "array"}}}}},
					{"required", {"busses", "cueMixes"}}},
				false},
			remapPorts);
		add(engine,
			{"bus.presets", 1,
				"The bus presets of a direction: standard ones with one bus of a common format, hardware ones made "
				"from the audio device's ports (all mono, or stereo pairs), and the user's own (bus.savePreset), "
				"which hide others of their name. Each has a name, a kind and its busses: name, format, ports, volume "
				"in dB, pre, eq and strip section objects, and children (name, format, parentChannels, volume, pre, "
				"eq and strip), and directRouting hardware mappings and active slots on output busses.",
				objectSchema({{"direction", directions}}, {"direction"}),
				{{"type", "object"}, {"properties", {{"presets", {{"type", "array"}}}}}, {"required", {"presets"}}},
				true},
			[](Project&, CommandContext& context)
			{ return Json{{"presets", busPresets(busDirection(context.parameters().at("direction")), context)}}; });
		add(engine,
			{"bus.applyPreset", 1,
				"Replaces the project's busses of a direction with a preset's (see bus.presets). Channels that used "
				"the old busses move to the new bus at the same place, or to none (inputs) or the main mix "
				"(outputs). The automation lanes of the old busses are removed, and so are the insert effects of old "
				"busses (plugin.insert): presets keep none. Restores saved Pre, EQ and Strip sections; old "
				"presets have them off. Returns the new busses.",
				presetName,
				{{"type", "object"}, {"properties", {{"busses", {{"type", "array"}}}}}, {"required", {"busses"}}},
				false},
			applyBusPreset);
		addControl(engine,
			{"bus.savePreset", 1,
				"Saves the project's busses of a direction as a user preset, for every project (the user setting "
				"audio.busPresets), replacing one of the same name. Includes parent and child Pre, EQ and Strip "
				"settings, but not the insert effects of output busses. A preset named Default is applied to new "
				"projects.",
				presetName, noResult, false},
			[this, &engine](CommandContext& context)
			{
				const Json& parameters = context.parameters();
				const auto name = parameters.at("name").get<std::string>();
				require(!name.empty(), "name must not be empty");
				const BusDirection direction = busDirection(parameters.at("direction"));
				const Json busses = presetBusses(m_project, direction);
				// From the presets in the settings file, so that those another GNUbase process saved stay.
				engine.modifySetting(context, "audio.busPresets",
					[direction, &name, &busses](const Json& value)
					{
						Json presets = value;
						Json& mine = presets[directionName(direction)];
						if (!mine.is_object())
							mine = Json::object();
						mine[name] = busses;
						return presets;
					});
				return Json::object();
			});
		addControl(engine,
			{"bus.removePreset", 1,
				"Removes one of the user's own bus presets, also one that another GNUbase process on the same settings "
				"folder removed already: then this one takes the presets of the settings file.",
				presetName, noResult, false},
			[&engine](CommandContext& context)
			{
				const Json& parameters = context.parameters();
				const auto name = parameters.at("name").get<std::string>();
				const BusDirection direction = busDirection(parameters.at("direction"));
				// One that another GNUbase process removed from the settings file is still in this process's copy
				// until it takes the file's value, which removing it here does.
				const bool listed = userPresets(direction, context).contains(name);
				engine.modifySetting(context, "audio.busPresets",
					[direction, &name, listed](const Json& value)
					{
						Json presets = value;
						Json& mine = presets[directionName(direction)];
						if (mine.is_object() && mine.erase(name) == 1)
							return presets;
						require(listed, "no user bus preset " + name + "; only the user's own presets go");
						return value;
					});
				return Json::object();
			});

		const Json cueSlot = {{"type", "integer"}, {"minimum", 1}, {"maximum", static_cast<int>(g_maxCueMixes)}};
		add(engine,
			{"cue.add", 1,
				"Adds a cue mix, one of up to eight cue channels that play cue sends to its device ports: the first "
				"free "
				"slot from 1 to 8, format (default stereo) and ports (one device port name per channel; none for "
				"silence), as bus.add takes them. Without a name it is named Cue n. Sends start off; channel.set "
				"cueSends sets them.",
				objectSchema(
					{{"name", stringSchema}, {"format", formats}, {"channels", integerSchema}, {"ports", portNames}}),
				resultSchema({"cue"}), false},
			addCue);
		add(engine,
			{"cue.set", 1,
				"Changes a cue mix by its slot: its name, format (channels) and ports, as cue.add takes them. Changing "
				"the format keeps ports only if they still match the new channel count, and clears them otherwise.",
				objectSchema({{"slot", cueSlot}, {"name", stringSchema}, {"format", formats},
								 {"channels", integerSchema}, {"ports", portNames}},
					{"slot"}),
				resultSchema({"cue"}), false},
			setCue);
		add(engine,
			{"cue.remove", 1, "Removes the cue mix in a slot and clears every channel's cue send to it.",
				objectSchema({{"slot", cueSlot}}, {"slot"}), noResult, false},
			removeCue);

		add(engine,
			{"cue.applyToSends", 1,
				"Applies one of the cue mix context menu's functions (reference manual pp. 530-532) to the cue sends "
				"of the given channels, in one undo step, and announces each changed channel as channel.changed. cue "
				"is the cue mix's slot, or allCues true for every cue mix; one of them is required. action is one of: "
				"changeLevels, which sets each send's level to level in dB, or adds level to it with relative "
				"(default false), clamped like the fader; useMixLevels, which sets each send's level to its "
				"channel's fader level and its preFader on, so changes in the main mix do not affect the cue sends; "
				"usePanSettings, which copies the channel's pan to each send; activate and deactivate, which switch "
				"the sends on or off; reset, which switches them off, sets their level to 0 dB and preFader off. "
				"Channels without cue sends (MIDI and VCA channels) are left alone. Returns the changed channels.",
				objectSchema({{"channels", arraySchema(idSchema)}, {"cue", cueSlot}, {"allCues", booleanSchema},
								 {"action",
									 enumSchema({"changeLevels", "useMixLevels", "usePanSettings", "activate",
										 "deactivate", "reset"})},
								 {"level", numberSchema}, {"relative", booleanSchema}},
					{"channels", "action"}),
				objectSchema({{"channels", arraySchema(idSchema)}}, {"channels"}), false},
			applyToSends);

		addEdit(engine,
			{"instrument.createRack", 1,
				"Creates a rack instrument in an instance folder under the top-level Rack Instruments folder, "
				"reusing the first folder of that name or adding it. instrument is a built-in instrument (see "
				"processor.list) or a plugin instrument id (\"<format>:<id>\", as channel.set takes). name defaults "
				"to the instrument's name. output "
				"is its audio destination, as in track.add. midiTrack (default true) also creates a MIDI track at the "
				"top level, named after and routed to the instrument. All additions are one undo step; failure adds "
				"nothing. The instrument starts with its default preset's sound (instrument.setDefaultPreset), and the "
				"return track and the MIDI track get its default quick controls, as quickControl.loadDefaults gives "
				"them. Returns the return track and channel, instance folder id and MIDI track id (0 if omitted).",
				objectSchema({{"instrument", stringSchema}, {"name", stringSchema}, {"output", idSchema},
								 {"midiTrack", booleanSchema}},
					{"instrument"}),
				objectSchema({{"track", {{"type", "object"}}}, {"channel", {{"type", "object"}}}, {"folder", idSchema},
								 {"midiTrack", idSchema}},
					{"track", "channel", "folder", "midiTrack"}),
				false},
			"Add Rack Instrument", [this, &engine, &manager, &hosts](Project& project, CommandContext& context)
			{ return createRackInstrument(*this, project, context, engine, manager, hosts); });
		add(engine,
			{"track.add", 1,
				"Adds a track and its channel. Tracks go into a folder with parent, at index among its tracks "
				"(default: last). rackInstrument creates a standalone instrument return, playing a built-in instrument "
				"or a plugin: its channel and "
				"automation belong to this track, but it has no MIDI parts, monitoring or recording. Separate MIDI "
				"tracks play to its channel with output; none is created automatically. Audio channels default to "
				"stereo; format or channels set another format, as in "
				"bus.add. timeBase is musical (positions in ticks, 1,720,320 to the quarter note, which follow tempo "
				"changes) or linear (in samples, which keep their time); without it the user setting "
				"editing.defaultTimeBase decides. "
				"Folders get a channel only with groupChannel. New channels play through the main output, "
				"or through the group channel of the nearest folder around them that has one, and audio tracks record "
				"from the first input bus; input, inputChannel, output, outputSideChainInput and instrument set "
				"them as channel.set does, and an "
				"instrument starts with its default preset's sound (instrument.setDefaultPreset). A new track that "
				"plays "
				"a built-in instrument, with instrument or as a MIDI track with such a channel as its output, gets "
				"the instrument's default quick controls, as quickControl.loadDefaults gives them. tracks moves "
				"those tracks, each listed once, into a new folder, in that order, as track.move does (Move Selected "
				"Tracks to New Folder); for a group track, their channels play into its channel (Group Track to "
				"Selected Tracks), and for an effect track, they send to its channel with send (1 to 16), or else "
				"their first send without a destination, switched on, after the fader and at the user setting "
				"audio.defaultSendLevel (Effect Track to Selected Tracks, Add Effect Track to Send). New audio "
				"channels' send panner links start from audio.linkSendPanners; existing tracks are unchanged. Tracks "
				"without "
				"an audio channel, such as MIDI tracks and folders without a group channel, without send those with "
				"no free send, and those whose routing would close a loop are left out; for a VCA track, their "
				"channels go into a new link group that it "
				"controls (linkGroup.add; Add VCA Track to Selected Tracks), tracks without a channel left out. "
				"projectFolder "
				"puts a group, effect or VCA track into the project's Group, FX or VCA folder, the first folder of "
				"that name "
				"at the top level, added at the end if there is none. With the user setting editing.applyFolderColor, "
				"a track added to a folder "
				"without a color takes the folder's. Marker tracks have no channel and stay at the top level; a "
				"project has at most 10, and a new one becomes the active marker track. Ruler tracks have no channel "
				"either; timeFormat is the time format their ruler shows (default barsBeats), and with timeOffsetOn "
				"(default false) it counts from timeOffset, a position in the track's time base or \"cursor\" (default "
				"0, the project start), instead of the project setup's start time and bar offset. The tempo track "
				"shows "
				"and "
				"edits the project's tempo (tempo.*), the signature track its time signatures (signature.*), the "
				"arranger track its arranger events (arranger.*), the transpose track its transpose events "
				"(transpose.*), the chord track its chord and scale events (chord.*): a project has one of each at "
				"most, without a channel, at the top level. Video tracks (video) hold the video events (videoEvent.*; "
				"reference manual pp. 166, 1526-1542): they have no channel either, and a project has at most two. "

				"A VCA track's channel is a VCA fader (reference manual p. 153): no audio, input or output, a fader "
				"that controls a link group (linkGroup.add). eventType is a MIDI or instrument track's Event Type "
				"(see track.set).",
				objectSchema({{"type", trackTypes}, {"name", stringSchema}, {"color", color}, {"parent", idSchema},
								 {"index", integerSchema}, {"format", formats}, {"channels", integerSchema},
								 {"timeBase", timeBases}, {"groupChannel", booleanSchema}, {"input", idSchema},
								 {"inputChannel", inputChannelSchema}, {"output", idSchema},
								 {"outputSideChainInput", integerSchema}, {"instrument", stringSchema},
								 {"timeFormat", timeFormats}, {"timeOffset", positionSchema},
								 {"timeOffsetOn", booleanSchema}, {"tracks", arraySchema(idSchema)},
								 {"send", integerSchema}, {"projectFolder", booleanSchema}, {"eventType", eventTypes}},
					{"type"}),
				{{"type", "object"},
					{"properties", {{"track", {{"type", "object"}}}, {"channel", {{"type", {"object", "null"}}}}}},
					{"required", {"track", "channel"}}},
				false},
			[this, &engine, &manager, &hosts](Project& project, CommandContext& context)
			{
				// A plugin instrument must be one the selectors offer (#73); a built-in one is checked in route.
				if (context.parameters().contains("instrument"))
					if (const auto instrument = context.parameters().at("instrument").get<std::string>();
						!instrument.empty() && processors::findBuiltin(instrument) == nullptr)
						requireInstrument(engine, manager, hosts, instrument);
				return addTrack(*this, project, context);
			});
		add(engine,
			{"track.set", 1,
				"Changes a track's name, color (#rrggbb, or null for the default), time base or, for ruler tracks, "
				"time format and time offset: timeOffset is a position in the track's time base, after a new "
				"timeBase in the same command in the new one, or \"cursor\" (Set Time Offset to Project Cursor "
				"Position), and timeOffsetOn switches it on or off (see track.add). A new time base keeps its events, "
				"parts, markers and automation at the same time; on "
				"a linear track they keep their time when the tempo changes too, the notes in its MIDI parts with "
				"them. enabled false "
				"disables an audio, instrument or MIDI track: it keeps its events and channel settings but plays "
				"nothing and is silent. groupChannel turns a folder's group channel on or off: a new one is stereo "
				"and plays through the next group channel up, or the main output; the audio of the tracks inside "
				"then plays through it, or without it through the next group channel up, or the main output, and "
				"its automation and the routing of other channels to it go, and it leaves its link group, which goes "
				"if it has no channels left (linkGroup.removed). Channels routed elsewhere by hand or disconnected "
				"keep their routing. With the user setting editing.applyFolderColor, a folder's new "
				"color goes to the tracks inside it. groupEditing turns a folder's Group Editing mode on or off "
				"(reference manual p. 274): in the project window, selecting an event, a part or a range on a track "
				"inside it then selects those of its other tracks with the same start and end too. picture is an image "
				"file (PNG, JPEG or SVG) that the mixer shows "
				"on the track's channel, or empty for none; a relative path is taken from the working folder, and "
				"project.save embeds the file (or, without embedMedia, refers to it), as it does media files. "
				"recordFolder, for an audio track, is the folder that its recordings go into (Set Record Folder, "
				"reference manual p. 343), made when a recording needs it, or empty for the project's media folder "
				"Audio; a folder inside the project's folder is kept relative to it and goes with the project, and a "
				"relative path is taken from there. If a recording can't be written there, recording.failed says so "
				"and it goes into the project's. drumMap "
				"is the drum map (drumMap.add) a MIDI or instrument "
				"track's notes play through, or 0 for none; articulationMap its articulation map "
				"(articulationMap.add), or 0 for none, whose remote triggers also select the sound slot of the notes "
				"played into the track (midi.inject, its MIDI input): a trigger key or program doesn't play but sends "
				"the slot's output events, and the notes after it get the slot's channel, transpose and velocity. "
				"nameList, for a MIDI or instrument track, is its name list (reference manual p. 1239), which names "
				"its pitches in the editors while it has no drum map: gm for GM Default, General MIDI's percussion "
				"sounds, pads for the names of the pads of the drum machine it plays (drum.create) or of the keys its "
				"plugin instrument names, device for the "
				"patch names of the MIDI device the track plays through (channel.set device), by program from the "
				"bank Bank Assignment gives its MIDI channel and else all banks, none for No Names. pitchbendGrid, "
				"for a MIDI or instrument track, sets its pitchbend controller lane's semitones "
				"grid (reference manual pp. 1173-1176), saved with the project: show (Show Semitones Grid), snap (Snap "
				"Pitchbend Events, which also activates show unless the same command says otherwise), up and down "
				"(Pitchbend Range: Up 1-96 and Down -96 to -1 semitones, default 2 and -2) and link (Link, while on a "
				"range given alone sets the other to its opposite). dynamicsMapping, for a MIDI or instrument track, "
				"is how its dynamics symbols play (controller.add's type dynamics, reference manual pp. 1177-1179), "
				"saved with the project; what isn't given stays: active, whether the track plays them (default "
				"false); changeVelocities, whether the notes from a symbol to the part's next one play with its "
				"velocity, a share of their own in percent; sendVolume, how it sends its volume: off (the default), "
				"cc11 (Expression), cc7 (Main Volume) or noteVolume, the volume expression of notes that have none of "
				"their own, for a track that plays an instrument, 127 at unity gain; sendController, the controller "
				"0-127 it sends, or -1 for none (the default); and levels, by symbol (pppp, ppp, pp, p, mp, mf, f, "
				"ff, fff and ffff) its velocity (1-200), volume and controller (0-127), as dynamics.levels gives them "
				"to begin with. lock, for audio, instrument, MIDI, group and "
				"effect tracks, is their Lock (reference manual pp. 171-180): while it is on, every command that would "
				"add, change, move or remove an event or part of the track, its patterns or its track versions' "
				"events, or remove the track with them, is refused; those that leave locked events (event.set lock) "
				"alone, such as range edits of several tracks, leave the track's alone too. transport.record is "
				"refused while the track is record-enabled, and automatic punch in records nothing on it. The track's "
				"own settings, its channel and its automation can still change. For the tempo and signature tracks, "
				"it is "
				"their Lock (reference manual pp. 162-163): while it is on, every command that would change the tempo "
				"track's events (tempo track) or the time signature events (signature track) is refused; a video "
				"track's Lock refuses every change to its video events (videoEvent.*). "
				"showThumbnails and showFrameNumbers are a video track's Show Thumbnails and Show Frame Numbers "
				"(reference "
				"manual p. 166), saved with the project. "
				"showClickPatterns is the signature track's Show Click Patterns, with which its lane shows each time "
				"signature event's click pattern, saved with "
				"the project. eventType is a MIDI or "
				"instrument track's Event Type (reference manual pp. 142-149, 173-178): midiPart (the default) or "
				"pattern, with which the parts drawn on it are pattern events (midiPart.add byEventType). "
				"writeAutomation, for a track with a channel, is its Write Automation (W, reference manual pp. "
				"870-871), saved with the project: while it is on, every parameter of the channel writes while "
				"playback runs as its lane's write does (automationLane.set), and a parameter without a lane gets "
				"one, reading, at its first write; turning it on also turns reading on for the track's existing "
				"lanes (p. 871) in the same undo step, passing it on to linked channels' lanes as automationLane.set "
				"does; turning it off punches out the running write passes of the "
				"lanes that don't write themselves. trimAutomation, for a track with a channel, is its trim mode of "
				"its own (reference manual pp. 888, 894), saved with the project: while it or automation.set's trim "
				"is on, write passes on the track's volume lanes trim them; with automation.set's freezeTrim "
				"onLeavingTrimMode, the track leaving trim mode (its trimAutomation off while trim is off) freezes "
				"its trim curves in this undo step. mute on a video track is its Mute Video Track button (reference "
				"manual p. 166) and decides whether its video plays (video.list, video.frameAt). mute and solo, for a "
				"folder without a group channel, are its own "
				"buttons (reference manual p. 221), saved with the project: while mute is on, every track inside it, "
				"nested folders included, is silent as if its own mute button were on, and while solo is on, they "
				"are heard as if each were soloed, with the other soloed channels (channel.set); the tracks' own "
				"buttons don't change. A folder that gets a group channel gives them to the channel, and takes "
				"them back from it. soloLanes, for an audio, instrument or MIDI track, are the lanes (from 0, "
				"event.set lane) whose Solo is on (reference manual p. 227), saved with the project: while there are "
				"any, only the events and parts on them play, takes behind others too, and the MIDI parts on them "
				"that are muted because an unmuted one on another lane plays there. Lanes past the track's last one "
				"with something on it don't count, and a frozen track plays its freeze file.",
				objectSchema(
					{{"track", idSchema}, {"name", stringSchema}, {"mute", booleanSchema}, {"solo", booleanSchema},
						{"color", color}, {"timeBase", timeBases}, {"timeFormat", timeFormats},
						{"timeOffset", positionSchema}, {"timeOffsetOn", booleanSchema}, {"enabled", booleanSchema},
						{"groupChannel", booleanSchema}, {"groupEditing", booleanSchema}, {"picture", stringSchema},
						{"recordFolder", stringSchema}, {"drumMap", idSchema}, {"articulationMap", idSchema},
						{"nameList", enumSchema({"none", "gm", "pads", "device"})},
						{"pitchbendGrid",
							objectSchema({{"show", booleanSchema}, {"snap", booleanSchema},
								{"up", {{"type", "integer"}, {"minimum", 1}, {"maximum", 96}}},
								{"down", {{"type", "integer"}, {"minimum", -96}, {"maximum", -1}}},
								{"link", booleanSchema}})},
						{"dynamicsMapping",
							objectSchema({{"active", booleanSchema}, {"changeVelocities", booleanSchema},
								{"sendVolume", enumSchema({"off", "cc11", "cc7", "noteVolume"})},
								{"sendController", {{"type", "integer"}, {"minimum", -1}, {"maximum", 127}}},
								{"levels",
									{{"type", "object"},
										{"additionalProperties",
											objectSchema({{"velocity", integerSchema}, {"volume", integerSchema},
												{"controller", integerSchema}})}}}})},
						{"lock", booleanSchema}, {"showClickPatterns", booleanSchema},
						{"showThumbnails", booleanSchema}, {"showFrameNumbers", booleanSchema},
						{"writeAutomation", booleanSchema}, {"trimAutomation", booleanSchema},
						{"eventType", eventTypes},
						{"soloLanes",
							{{"type", "array"}, {"items", {{"type", "integer"}, {"minimum", 0}, {"maximum", 1000}}}}}},
					{"track"}),
				resultSchema({"track"}), false},
			[this](Project& project, CommandContext& context)
			{
				const ObjectId id = context.parameters().at("track").get<ObjectId>();
				const bool trimmed = project.trackById.count(id) != 0 && inTrimMode(project.trackById.at(id));
				Json result = setTrack(project, context, projectFolder());
				// Write turned off punches out the passes it wrote (reference manual p. 885).
				const Track& track = project.trackById.at(id);
				if (!track.writeAutomation)
					for (const auto& [laneId, lane] : project.automation)
						if (lane.track == track.id && !lane.write)
							endPassOfLane(project, context, laneId);
				// Freeze Trim On Leaving Trim Mode, for the track (p. 894).
				if (trimmed && !inTrimMode(track) && project.automationSettings.freezeTrim == "onLeavingTrimMode")
					freezeTrims(
						project, context, [&track](const AutomationLane& lane) { return lane.track == track.id; });
				return result;
			});
		add(engine,
			{"track.move", 1,
				"Moves a track, with what it contains, into a folder (parent, 0 for the top level) at index among its "
				"tracks. Where the group channel of the nearest folder around a moved track changes, its audio and "
				"that of the tracks inside it follows: into a folder with a group channel it plays through that, out "
				"of it through the next group channel up, or the main output. Channels routed elsewhere by hand or "
				"disconnected, and routes that would make a loop, stay as they are. With the user setting "
				"editing.applyFolderColor, tracks moved into a folder with a color take it.",
				objectSchema({{"track", idSchema}, {"parent", idSchema}, {"index", integerSchema}},
					{"track", "parent", "index"}),
				noResult, false},
			moveTrack);
		add(engine,
			{"track.remove", 1,
				"Removes a track with its channel, events, parts or markers; a folder also removes the tracks inside "
				"it. The channel leaves its link group, which goes if it has no channels left (linkGroup.removed); a "
				"VCA track's group links the volume again (linkGroup.changed). "
				"Without the active marker track, the topmost marker track becomes the active one.",
				objectSchema({{"track", idSchema}}, {"track"}), noResult, false},
			removeTrack);
		add(engine,
			{"track.removeEmpty", 1,
				"Removes the empty tracks (Remove Empty Tracks, reference manual p. 213): audio, instrument, MIDI, "
				"video "
				"and marker tracks without events, parts, markers or automation, and folders without tracks, unless "
				"another track's channel plays or sends into theirs (an instrument track a MIDI track plays, a "
				"folder's group channel). Plugins in a channel's slots and an instrument track's instrument don't keep "
				"a track. Group, effect, VCA, ruler, tempo and signature tracks stay. The channels of the tracks it "
				"removes "
				"leave their link groups, and a group left without channels goes (linkGroup.removed). If the active "
				"marker track goes, "
				"the topmost marker track that stays becomes the active one. What it removes "
				"can leave others empty, such as a folder that held only empty tracks, so it looks again until no "
				"empty track is left. One undo step; none if nothing is empty. Returns the tracks removed, from top "
				"to bottom, with those inside removed folders.",
				objectSchema(Json::object()),
				Json{{"type", "object"}, {"properties", {{"tracks", arraySchema(idSchema)}}}, {"required", {"tracks"}}},
				false},
			removeEmptyTracks);
		add(engine,
			{"track.duplicate", 1,
				"Duplicates a track below it: its channel with every setting, its events, parts, patterns, markers and "
				"video events, and automation, and for a folder the tracks inside it, whose channels play through the "
				"copies of the "
				"group channels they played through. Hosted plugins are copied as they are now, with what "
				"was changed in their editors. Returns the copy.",
				objectSchema({{"track", idSchema}}, {"track"}), resultSchema({"track"}), false},
			[this](Project& project, CommandContext& context)
			{
				const std::vector<ObjectId> slots =
					slotsInside(project, context.parameters().at("track").get<ObjectId>());
				return duplicateTrack(project, context, liveStates(slots));
			});

		add(engine,
			{"channel.set", 1,
				"Changes a channel's format (or channels, as in bus.add; refused if it invalidates a child bus), "
				"input (an input bus, an output bus or a "
				"group or effect channel, which the audio track then records from: it plays what they play, such as a "
				"downmix of the tracks routed to a group, as long as its own audio doesn't come back to it), "
				"inputChannel "
				"(the one channel of its input bus that a mono audio track records and monitors, counted from 0 in the "
				"bus's speakers, or null for the whole bus: the track then monitors the bus's downmix and records its "
				"first "
				"channel; an input without an inputChannel takes the whole bus) or output "
				"(an output bus or a group channel; for MIDI tracks an instrument channel). 0 disconnects. Audio "
				"converts "
				"between formats where a channel feeds a destination of another one: speakers both formats have "
				"connect, the others are mixed down (5.1 to stereo: C and LFE into L and R at -3 dB, Ls into L and Rs "
				"into R at -6 dB; 7.1 to 5.1: Sl and Sr into the front and surround sides at -3 dB) or up (mono to C, "
				"or to L and R at the pan law's center). instrument is the instrument an instrument track or rack "
				"return plays: a built-in instrument (see processor.list), a plugin id (\"<format>:<id>\", as "
				"plugins.get lists) or an external instrument (\"externalInstrument:<name>\", see "
				"externalInstrument.add), or empty for none. "
				"Loading a different nonempty instrument activates it and resets its parameters and A/B banks; "
				"reselecting the same instrument or unloading preserves its activation. volume "
				"is the fader in "
				"dB, from -144 (silence) to the project's maxVolume (default 0); values beyond them stop there. The "
				"panner depends on the routing: a mono channel on a stereo destination has its position pan, -1 "
				"(left) to 1 (right), placed with the project's pan law; a stereo channel on a stereo or mono "
				"destination has the balance panner (panner balance, the default: pan turns down the other side) or "
				"the combined panner (panner combined: panLeft and panRight place its left and right channel, by "
				"default -1 and 1). panBypass plays mono channels at the center and stereo ones hard left and right. "
				"On a surround, 3D or Ambisonics destination mono and stereo channels have the surround panner: pan "
				"and surround's front (-1 rear to 1 front, default 1) and height (0 ear level, 1 the top speakers, "
				"below 0 only in Ambisonics) place the channel in the room, width (0 to 100 %) and rotation (degrees) "
				"a stereo channel's sides around that; centerDistribution and front-, side-, rear- and "
				"heightDivergence (0 to 100 %) spread it over more speakers, lfe is the LFE channel's level and "
				"sourceSize how diffuse the source is in Ambisonics. depth and signalHeight (0 to 100 % each, default "
				"0) spread the sides of a stereo channel from the rear to the front and from the bottom to the top, "
				"and tiltX and tiltY (degrees, -90 to 90, default 0) tilt them around the source's own left-right "
				"and rear-front axes; elevation (default true) off puts the source at the bottom, whatever height "
				"says. channelPanner picks the panner (\"panner\", the "
				"default: the one the routing gives) or the format converter (\"converter\") where the converter is "
				"the alternative to that panner: where the channel and its destination have other speakers and one "
				"of them is wider than stereo (reference manual pp. 831-833; a channel wider than its destination "
				"has the converter anyway and keeps the choice for a destination it applies to). For an ADM object's "
				"source track, the Object "
				"Mode (reference manual p. 854) has objectZones, the active speaker zones (at least one of front, "
				"rear, left and right, default all), speakerSnap (default false), which plays the channel on the "
				"closest active speaker, and objectSize (0 to 100 %, default 0), which spreads it over the active "
				"speakers and is off while speakerSnap is on. They apply only while the track is an object's source "
				"track; otherwise the saved values stay and the channel plays without them. speakerStates (audio "
				"channels only) changes the "
				"panner window's speaker states (reference manual p. 829), keyed by speaker name (\"L\", \"LFE\", "
				"\"ACN0\" and so on): each speaker's solo, mute and disabled, of which only the flags given change; a "
				"disabled speaker's share goes to the other speakers at constant power, and while any speaker is "
				"soloed only the soloed ones play. Solo and mute cannot be automated. On a speaker destination an "
				"Ambisonics channel has the Ambisonics decoder, whose surround fields decoderFlipLeftRight, "
				"decoderFlipFrontBack, decoderFlipTopBottom, decoderLfe, decoderOutput, decoderFrontFocus, "
				"decoderOffFocus, decoderSize, decoderFollowHead, decoderAzimuth and decoderElevation shape the "
				"decoded sound, decoderHeadTracking turns the field by the head tracking orientation and decoderYaw, "
				"decoderPitch and decoderRoll turn it by those degrees instead, and decoderHeadphones decodes "
				"binaurally with the built-in HRTF set on a stereo destination instead of the two speakers (see "
				"docs/features/surround.md). A channel wider than its destination has the format converter in place "
				"of its panner (reference manual pp. 831, 834-835), and converter changes its settings, each only "
				"where it is given: centerLevel, lfeLevel, surroundLevel, sideLevel and topLevel (dB, -144 to 12, "
				"default 0), the levels of the channels a downmix folds into others; gain (dB, -144 to 12, default "
				"0), the global gain on every output channel; inputs and outputs ({solo: [...], mute: [...]}, speaker "
				"names, empty by default), the converter's own input and output channels' solo and mute, where a "
				"muted channel doesn't play and only the soloed ones play while any is; soloFront, soloSurround, "
				"soloSide, soloTop and soloLfe (default false), which solo the channels of their kind at the input "
				"and the output, the front ones being L, R and C; listenToCenter and listenSurroundFront (default "
				"false), which play only the soloed channels through the C, or in equal parts through L and R where "
				"the destination has none, and the surround and side ones through the front speaker of their side at "
				"-6.02 dB; and lfeLowPass, ltRt and ltRtPhaseShift (default false), the low-pass on the LFE channel, "
				"the Lt/Rt matrix encoding of a 5.1 mix into stereo and its 90-degree phase shift, switching which on "
				"sets surroundLevel to -1.2 dB unless the change gives one. The settings play only where the channel "
				"is wider than its destination, and stay for the next destination that needs them; a cue send of a "
				"channel wider than its cue mix has a converter of its own in cueSends. Automation of "
				"volume, pan, panLeft and panRight "
				"overrides them while it plays; changes glide over 5 ms. MIDI channels have no audio: midiVolume "
				"and midiPan (0 to 127, 64 is the center pan, null for none, the default) are sent to the "
				"instrument as MIDI volume (CC 7) and pan (CC 10) on its midiChannel, whenever they change and when "
				"playback starts or jumps; automation of those controllers on that channel overrides them. program (0 "
				"to 127) and bank (0 to 16383, null for none, the default) are a MIDI channel's patch: the program "
				"change, after bank select MSB (CC 0) and LSB (CC 32) if bank is set, goes to the instrument on its "
				"midiChannel whenever they change and when playback starts or jumps; without a program nothing is "
				"sent. A channel that plays an external instrument (externalInstrument.add) has them too: they go to "
				"its MIDI device on MIDI channel 1, and another instrument clears them. midiChannel is the MIDI "
				"channel they go out on, 0 to 15, or null (Any, the default) for MIDI "
				"channel 1. A MIDI track set to a channel also plays its parts' notes and controller events, what its "
				"input plays and its MIDI automation on it; Any keeps their own channels. device names the "
				"installed MIDI device (midiDevice.install) whose patches choose them, or is empty. midiPort is the "
				"MIDI output port a MIDI channel plays to instead of an instrument, by its key in midi.portSettings "
				"(backend/out/id, see midi.ports), or empty for none, the default: its events go there at the times "
				"of their frames, one output latency ahead, and are dropped while the port isn't connected, which "
				"keeps "
				"the routing; setting it "
				"clears output, and an output clears it. monitor and "
				"recordEnable are an audio track's buttons: monitor hears the input bus, recordEnable arms the track "
				"for recording "
				"and, by the user setting audio.autoMonitoring, monitors too: manual never, whileRecordEnabled always, "
				"whileRecording while the transport records, tapeMachine while it stands or records (the default). "
				"Monitoring glides in and out over one audio block. MIDI and instrument tracks have them too: "
				"recordEnable arms the track for MIDI recording, and while either is on, the track plays what comes "
				"from its MIDI input, midiInput: all (all MIDI inputs, the default), chordPads (only the chord pads, "
				"which play into it also with Chord Pad Output Mode off, chordPads.set outputMode), none, or a single "
				"MIDI input port, by its midi.portSettings key such as dummy/in/Keys (reference manual p. 348), also "
				"one outside all MIDI inputs or not there now. "
				"inputTransformer (MIDI "
				"and instrument tracks): {mode, modules}, mode off, track (its own modules) or project (those of "
				"midi.setInputTransformer), modules as midi.setInputTransformer takes them; the modules that are on "
				"change what the track's MIDI input plays, before it plays and records it. monitor and "
				"recordEnable stay off on a frozen track and on a MIDI track that plays a frozen instrument track "
				"(track.freeze): they can't be turned on, nor such a track routed to one with them on, and linked "
				"channels and VCA faders don't pass them on to it. delay (audio, MIDI and instrument tracks; reference "
				"manual p. 171) plays the track's events and parts later by that many ms, or earlier if it is "
				"negative, -2000 to 2000 (default 0), without moving them in the project. MIDI that would play before "
				"the project start plays at it; audio is cut there. "
				"Automation and what is played or monitored live aren't delayed. A frozen track's delay is in its "
				"freeze file and can't be changed, nor that of a MIDI track that plays a frozen instrument track. "
				"mute silences a channel; with the user setting "
				"audio.groupMuteSources on, muting a group channel (a group track or a folder's group channel) also "
				"mutes the channels directly routed to it, and unmuting it unmutes them, including those muted before, "
				"in the same undo step and with channel.changed for each; mute automation is unaffected. On a MIDI "
				"track, a mute drops the controllers, program, pitch bend and channel pressure of its parts and input "
				"and unmuting sends the latest of each, a kept bank select before the track's own later program "
				"change; a later program change of another track on that MIDI channel isn't sent after the bank "
				"select, so the instrument keeps that program and takes the bank with its next program change. "
				"while any channel is "
				"soloed (solo), only the soloed ones, the channels they play through (groups, instruments) and the "
				"channels that play into them are heard; exclusive with solo true turns every other channel's solo "
				"off, and every folder's own solo (track.set), and does nothing without it; "
				"soloDefeat keeps a channel and the channels it plays through heard while others are soloed. listen "
				"(not MIDI channels) also plays the channel after its fader on the monitoring bus, the main mix, which "
				"is turned down to the user setting audio.listenDim while any channel listens; the listening channels "
				"play there at audio.listenLevel, and their signal flow stays as it is. Muting, soloing and the dim "
				"glide over one audio block. notes is the "
				"channel's notepad, the user's text about it. modifiers (MIDI and instrument tracks; it changes only "
				"what it has, as project.get shows it) changes how the track's notes play, not the notes, both those "
				"of its parts and those played into it live: bypass, transpose (semitones, -127 to 127; notes beyond "
				"0 to 127 don't play), velocityShift (-127 to 127, added to MIDI 1.0 velocities), velocityCompression "
				"and lengthCompression ([numerator, denominator], each 1 to 16: multipliers of velocities, before the "
				"shift, and of lengths), random (two generators, [{target (off, position, pitch, velocity or length), "
				"minimum, maximum}]: each adds a value from its minimum to its maximum to every note, the same on "
				"every playback; positions and lengths in ticks, up to a quarter note either way, the others up to "
				"127; live notes get pitch and velocity only) and range (two, [{target (off, velocityLimit, "
				"velocityFilter, noteLimit or noteFilter), minimum, maximum (0 to 127)}], in order after the others: "
				"the limits move velocities to the nearest end and pitches by octaves into the range, the filters "
				"leave out the notes outside it). applyTuning applies Hermode tuning to the notes the track plays, "
				"and useForAnalysis makes its notes the harmony the retuning follows, as project.set's hmtType and "
				"hmtDepth choose. midiInserts and midiSends (MIDI and instrument tracks; each changes "
				"only what it has, as project.get shows them) are the track's four MIDI insert and four MIDI send "
				"slots, which run GNUbase's built-in MIDI effects (midiEffect.list) on the track's own events after "
				"the modifiers: {bypass (all slots of the section), pre (sends only: they get the events before the "
				"modifiers and the inserts), divider (inserts only, 0 to 4: the slots above it play what comes into "
				"the track live, before it records, and not its parts), slots: [{effect (an id, or empty for none; "
				"another effect starts from its defaults), on, parameters {key: value, a number or an option's "
				"name}, chords (the chord generator only: the chords of single keys, which play instead of the chord "
				"chosen, each with its key, a MIDI note, its pitches and its name as chord), "
				"output (sends only: an instrument track's channel or a MIDI output port key, backend/out/id, "
				"0 for the track's own output; a slot without an effect has none: 0, which removing its effect "
				"sets)}]}. "
				"The inserts play in "
				"order, each on what the one before it played; each send plays its effect's events beside them. "
				"Changing which effects play ends the notes the track sounds. The channel "
				"strip's sections (audio channels only; "
				"each object changes only what it has, as project.get shows them) run before the fader: pre "
				"{gain (dB, -24 to 24), phase (inverts the polarity), lowCut and highCut {on, frequency (Hz, 20 or "
				"for the high cut 50 to 20000), slope (6, 12, 24, 36 or 48 dB per octave)}} before the pre-fader "
				"plugin slots; after them strip {gate {on, threshold (dB, -80 to 0), range (dB, -80 to 0), attack (ms, "
				"0.01 to 100), release (ms, 1 to 4000), filter, filterFrequency (Hz, 25 to 20000) and filterQ (0.1 to "
				"12) "
				"(it detects a band of its input only), listen (plays that band)}, compressor {on, type (standard, "
				"tube "
				"or vintage, the one that plays), threshold (dB, -60 to 0), ratio (1 to 20), attack (ms, 0.1 to 100), "
				"release (ms, 10 to 2000), makeup (dB, 0 to 24), autoMakeup (half of what a signal at 0 dB loses "
				"instead), softKnee (on by default: the curve bends over 6 dB around the threshold), highRatio (20 "
				"instead of ratio), hold (ms, 0 to 5000: how long the reduction stays before the release), analysis "
				"(%, 0 goes by peaks, 100 by the RMS level) and dryMix (%, how much of its input is added)}, whose "
				"settings but sideChain are the standard type's; the others have a fixed "
				"threshold of -20 dB and settings of their own, tubeCompressor and vintageCompressor {input (dB, -24 "
				"to "
				"48: pushes the signal over the threshold), output (dB, from -24 or -48 to 24), attack (ms, 0.1 to "
				"100), "
				"release (ms, 10 to 1000), mix (%, the compressed signal's share), ratio (low or high; 2:1, 4:1, 8:1 "
				"or "
				"20:1)}, the tube one also drive (dB, 0 to 24, of the tube's curve), character (%, lets the lows pass "
				"it "
				"and gives the highs overtones) and the gate's filter with filterType (lowPass, bandPass or highPass), "
				"the vintage one punch (lets the start of sounds pass)}, then eq {bypass, bands: "
				"[{band (1 to 4), on, type (bell; band 1 also lowShelf or lowCut, band 4 highShelf or highCut, cuts "
				"at 12 dB per octave), frequency (Hz, 20 to 20000), gain (dB, -24 to 24), q (0.1 to 12)}]}, then "
				"the strip's tools {on, type (deEsser or envelopeShaper, the one that plays)} with the settings "
				"deEsser {threshold (dB, -50 to 0), reduction (%, how much of what is above it goes), autoThreshold "
				"(it follows the signal's level instead), release (ms, 1 to 1000), lowFrequency and highFrequency (Hz, "
				"100 to 20000: the band's edges), solo (plays the band only), diff (plays what it takes away)} and "
				"envelopeShaper {attack and release (dB, -20 to 20: louder or softer attacks and ends of sounds), "
				"attackLength (ms, 5 to 200), output (dB, -24 to 24)}, saturation {on, type (tape, tube or "
				"tapeMachine), drive (dB, "
				"0 to 24), lowFilter (dB, -12 to 12, a shelf at 100 Hz), highFilter (Hz, 1000 to 20000, a cut that is "
				"off at 20000), dual (two tape machines) and autoGain (takes half of the drive back), both for tape "
				"only, output (dB, -24 to 24)}, whose type tapeMachine has settings of its own, tapeMachine "
				"{saturation (%), lowFrequency and highFrequency (Hz, 20 to 20000: the edges of the band it saturates, "
				"the rest stays as it is), highAdjust (dB, -12 to 12, a shelf on the saturated highs) and "
				"highAdjustOn, solo (plays the band only), output (dB, -24 to 24)}, and limiter {on, type (brickwall, "
				"standard or maximizer), threshold "
				"(dB, "
				"-30 to 0: no sample leaves above it), release (ms, 1 to 1000)}, whose other types have settings of "
				"their "
				"own, standardLimiter {input (dB, -24 to 24), output (dB, -30 to 0: the highest level), release (ms, "
				"0.1 "
				"to 1000)} and maximizer {optimize (dB, 0 to 24: the gain into the limiting), mix (%, the limited "
				"signal's share; the rest is the input, unlimited), output (as the standard limiter's), softClip, mode "
				"(classic or modern), and for modern release (ms, 1 to 1000) and recover (%, the share of the "
				"reduction "
				"that goes at once)}; all types have 1 ms of latency. autoRelease, which the gate, the compressors and "
				"the two limiters have, finds the release from the sound. sideChain of the gate, the compressor and "
				"the "
				"tools makes them go by their side-chain sources (channel.setSideChain). order lists all six modules "
				"(gate, compressor, equalizer, tools, saturation, limiter) in the order the signal passes them, by "
				"default this one; another one fades out and in over 10 ms. preInserts puts them before the "
				"pre-fader plugin slots instead of after them (p. 503). Everything starts off; "
				"changes glide, the modules but the limiter "
				"crossfade with their input over 5 ms when they switch on or off, and turning the limiter on "
				"changes the channel's latency and starts it with 1 ms of silence. preFaderSlots (audio channels "
				"only, 0 to 16, 16 by default) is how many of the channel's plugin slots, from the top, are before "
				"the fader; the slots below it run after the fader (reference manual pp. 477, 544). sends (audio "
				"channels only) "
				"changes the channel's sixteen sends, each by its send number (1 to 16) and only in what it has: "
				"destination (a group/effect channel or its child bus, or a plugin's or strip's side-chain input as "
				"described below, 0 for none), on, level (dB, from -144 to the "
				"project's "
				"maxVolume, stopping there, default 0) and preFader (before the fader and the mute button, after the "
				"strip's sections; default after the fader). Post-fader sends tap immediately after the fader, "
				"before the channel panner and post-fader inserts. Each send has pan (-1 to 1), panner (balance or "
				"combined), panLeft/panRight (-1 to 1), linkPan (default false) and, for a destination wider than "
				"stereo, its own surround panner settings in surround (as channel.set's surround, without the "
				"decoder's and the Object Mode's; project.get leaves "
				"surround out while they are the defaults), and speakerStates, its destination's speaker states as "
				"channel.set's (project.get leaves them out while there are none). Linked panners follow the "
				"channel's pan values, mode, surround settings, speaker states and bypass; setting pan, panLeft, "
				"panRight, panner, surround or speakerStates while linked fails: unlink first. "
				"A send pan edit never changes the dry signal. A send starts off and without a destination. "
				"cueSends (audio channels only) changes the channel's sends to the cue mixes, each by its cue slot (1 "
				"to 8) "
				"and only in what it has: on, level (dB, clamped like the fader), pan (-1 to 1), preFader (before "
				"the "
				"fader and the mute button, after the strip's sections, default after the fader) and, for a surround "
				"cue mix, its own surround panner settings in surround and speaker states in speakerStates (as a "
				"send's; project.get leaves them out while they are the defaults). A cue send starts "
				"off, "
				"at 0 dB, centered and after the fader. cueSendsBypass (audio channels only, default false) bypasses "
				"all of the channel's cue sends: while it is on, none of them plays (Cue Sends Bypass, reference "
				"manual p. 512). "
				"directRouting (audio channels only; each object changes only what it has, as project.get shows it) "
				"changes the channel's direct routing after the fader and panner: summing (default false: one slot "
				"plays; true: all active slots play together), routes [{slot (1 to 8), destination (slot 1 mirrors "
				"the channel's output, which its destination sets; the others take an output bus, a group or an "
				"effect channel or child, or a plugin's side-chain input, 0 for none; a non-zero destination can be "
				"used by only one slot of the "
				"channel, so a slot refusing one another already uses fails with an error), active (default false "
				"except slot 1; activating a slot switches to it unless summing; a slot without a destination can't "
				"be active)}]. An output, a direct route or a send of a channel with audio reaches a plugin's "
				"side-chain input (reference manual pp. 559, 996-997) with the plugin's slot id as its destination, or "
				"for a hosted plugin instrument its channel id. It goes to the plugin's first side-chain input, or to "
				"the one that outputSideChainInput, or sideChainInput beside a send's or direct route's destination, "
				"gives (0 for the first, which project.get leaves out; plugin.sideChainRouting lists them); "
				"from 1000 on it goes into the channel strip of the channel with audio that is the destination "
				"instead: 1000 its gate, 1001 its compressor and 1002 its tools (channel.sideChainRouting); "
				"two inputs of a plugin count as two destinations. The route is cleared when that plugin goes, moves "
				"to another "
				"channel or, for an instrument, is replaced. Unless summing, "
				"slot 1 plays when no slot is active; turning summing off keeps the lowest active slot. Neither "
				"an output, a direct route, a send nor an input may lead back to the channel through other "
				"outputs, direct routes, sends, inputs and MIDI sends, on or off, so routing never makes a loop; "
				"removing a "
				"destination's track clears the destination and the inputs of the tracks that recorded from it. A "
				"send's level and on glide over one audio block. While playback runs, a change of volume, pan, "
				"panLeft, panRight, "
				"mute, a send control (sendLevel, sendOn or sendPreFader, number 1-16), a direct routing switch "
				"(directRoute, number the slot 1-8, on every channel the switch goes on to) or a section parameter "
				"that "
				"pre, eq or strip changes "
				"(strip, as parameter.list names them), or sets to another value than its lane plays, is written as a "
				"point of its lane's write pass while the "
				"lane or the track writes (automationLane.set, track.set's writeAutomation). A VCA track's channel has "
				"volume, mute, solo, "
				"soloDefeat, listen, "
				"monitor and recordEnable only. On a channel in a link group (linkGroup.add) the changes the group "
				"links go on to its other channels, the fader and the pan by as much as they moved (a volume or a send "
				"level below -60 dB counts as -60 dB, so that offsets last through silence), unless linked is "
				"false; a VCA fader's buttons go on to the channels of the group it controls, all in the same undo "
				"step. from, an object with volume, pan, panLeft, panRight, midiPan, sends (send and level), pre, eq "
				"and strip as in the command, gives the values that they move from there in place of the static ones: "
				"what the control showed when the user took it, such as what its automation played "
				"(automation.values). Give only what the command changes. "
				"With absolute (default false; the mixer's Abs, reference manual p. 460) the linked channels' "
				"fader, pan, equalizer, dynamics and send levels take the values as given instead. quickLink (Q-Link, "
				"p. 461): channel ids that take the change too, with the channels linked to them, as if a group linked "
				"them "
				"all, also while linked is false; they also take the pre section, panLeft, panRight, panBypass, "
				"cueSendsBypass, midiPan and cueSends, which no group links. A group that links the routing, and "
				"quickLink, pass "
				"directRouting "
				"on as given, to each audio channel that can take it (Summing Mode, destinations and activations; "
				"a channel that can't, such as one without a destination in the slot to activate, keeps its own). With "
				"released (default false) the command also says that the control "
				"of the parameters it "
				"sets was released (the mouse button up): a lane that a locate or a cycle jump punched out while its "
				"control was held writes again from the next touch, and in touch mode the release is the punch out of "
				"a running pass (reference manual p. 894). Another built-in instrument starts with its default "
				"preset's sound (instrument.setDefaultPreset), in the same undo step.",
				objectSchema(
					{{"channel", idSchema}, {"format", formats}, {"channels", integerSchema}, {"input", idSchema},
						{"inputChannel", inputChannelSchema}, {"output", idSchema},
						{"outputSideChainInput", integerSchema}, {"instrument", stringSchema},
						{"panner", enumSchema({"balance", "combined"})}, {"panLeft", numberSchema},
						{"panRight", numberSchema}, {"panBypass", booleanSchema},
						{"channelPanner", {{"type", "string"}, {"enum", {"panner", "converter"}}}},
						{"midiVolume", {{"type", {"integer", "null"}}}}, {"midiPan", {{"type", {"integer", "null"}}}},
						{"program", {{"type", {"integer", "null"}}}}, {"bank", {{"type", {"integer", "null"}}}},
						{"midiChannel", {{"type", {"integer", "null"}}}}, {"device", stringSchema},
						{"midiPort", stringSchema}, {"volume", numberSchema}, {"pan", numberSchema},
						{"monitor", booleanSchema}, {"recordEnable", booleanSchema}, {"midiInput", stringSchema},
						{"latencyCompensation", booleanSchema}, {"delay", numberSchema}, {"mute", booleanSchema},
						{"solo", booleanSchema}, {"exclusive", booleanSchema}, {"soloDefeat", booleanSchema},
						{"listen", booleanSchema}, {"notes", stringSchema}, {"linked", booleanSchema},
						{"absolute", booleanSchema}, {"quickLink", arraySchema(idSchema)}, {"released", booleanSchema},
						{"pre", sections[0]}, {"eq", sections[1]}, {"strip", sections[2]}, {"surround", sections[3]},
						{"speakerStates", speakersSchema}, {"converter", converterSchema},
						{"modifiers", {{"type", "object"}}}, {"midiInserts", {{"type", "object"}}},
						{"midiSends",
							{{"type", "object"},
								{"properties",
									{{"slots",
										arraySchema({{"type", "object"},
											{"properties",
												{{"output",
													{{"type", Json::array({"integer", "string"})},
														{"description",
															"An instrument channel id, a MIDI output port key, or 0 "
															"for Track Output."}}}}}})}}}}},
						{"inputTransformer", {{"type", "object"}}}, {"preFaderSlots", integerSchema},
						{"sends", sendsSchema},
						{"from",
							objectSchema({{"volume", numberSchema}, {"pan", numberSchema}, {"panLeft", numberSchema},
								{"panRight", numberSchema}, {"midiPan", integerSchema}, {"sends", sendsSchema},
								{"pre", sections[0]}, {"eq", sections[1]}, {"strip", sections[2]},
								{"surround", sections[3]}, {"speakerStates", speakersSchema},
								{"converter", converterSchema}})},
						{"cueSends",
							arraySchema(
								objectSchema({{"cue", integerSchema}, {"on", booleanSchema}, {"level", numberSchema},
												 {"pan", numberSchema}, {"preFader", booleanSchema},
												 {"surround", pannerSurroundSchema}, {"speakerStates", speakersSchema},
												 {"converter", converterSchema}},
									{"cue"}))},
						{"cueSendsBypass", booleanSchema},
						{"directRouting",
							{{"type", "object"},
								{"properties",
									{{"summing", booleanSchema},
										{"routes",
											arraySchema(objectSchema(
												{{"slot", integerSchema},
													{"destination",
														{{"type", "integer"},
															{"description",
																"Slot 1 mirrors the channel's output; a non-zero "
																"destination can be used by only one slot of the "
																"channel."}}},
													{"sideChainInput", integerSchema}, {"active", booleanSchema}},
												{"slot"}))}}}}}},
					{"channel"}),
				resultSchema({"channel"}), false},
			[this, &engine, &manager, &hosts](Project& project, CommandContext& context)
			{
				// A plugin instrument must be one the selectors offer (#73); a built-in one is checked in route.
				if (context.parameters().contains("instrument"))
					if (const auto instrument = context.parameters().at("instrument").get<std::string>();
						!instrument.empty() && processors::findBuiltin(instrument) == nullptr)
						requireInstrument(engine, manager, hosts, instrument);
				const ObjectId channel = context.parameters().at("channel").get<ObjectId>();
				std::optional<Channel> before;                 // for the automation it writes
				std::optional<ChannelSections> sectionsBefore; // for automation.touched
				if (const auto found = project.channels.find(channel); found != project.channels.end())
				{
					if (writesAutomation(project))
						before = found->second;
					const Json& given = context.parameters();
					if (given.contains("pre") || given.contains("eq") || given.contains("strip"))
						sectionsBefore = found->second.sections;
				}
				// The Record Enable button decides: the track no longer follows the selection (#2887), nor do those
				// that a link group, a VCA fader or quickLink passes the button on to.
				std::set<ObjectId> decided;
				if (context.parameters().contains("recordEnable") && project.channels.count(channel) != 0)
				{
					auto quick = context.parameters().value("quickLink", std::vector<ObjectId>{});
					quick.erase(std::remove_if(quick.begin(), quick.end(),
									[&project](ObjectId id) { return project.channels.count(id) == 0; }),
						quick.end()); // setChannel refuses them
					const std::vector<ObjectId> linked =
						linkedTo(project, channel, "recordEnable", context.parameters().value("linked", true), quick);
					decided.insert(linked.begin(), linked.end());
					decided.insert(channel);
				}
				bool followed = false;
				for (const ObjectId id : decided)
					followed = std::exchange(project.channels.at(id).recordFollows, false) || followed;
				std::map<ObjectId, uint8_t> actives;
				if (context.parameters().contains("directRouting"))
					for (const auto& [id, each] : project.channels)
						actives[id] = each.directRouting.actives;
				Json result = setChannel(project, context);
				for (const ObjectId id : decided)
					m_followedTracks.erase(project.channels.at(id).track);
				if (followed)
					announceHistory(context, true); // no undo step tells of it
				// The last touched parameters (automation.touched): the keys channel.set automates, as the mixer's
				// fader, pan knob and mute button send them, announced once per call that touched any, so that a
				// touch shows even when the parameter was the last touched one already (QC Learn Mode, p. 1009).
				const Json& parameters = context.parameters();
				bool touched = false;
				for (const char* key : {"volume", "pan", "panLeft", "panRight", "mute"})
					if (parameters.contains(key))
					{
						recordTouchedParameter(project, channel, Json{{"type", key}});
						touched = true;
					}
				if (parameters.contains("sends"))
					for (const Json& send : parameters.at("sends"))
						for (const auto& [key, type] : {std::pair{"level", "sendLevel"}, std::pair{"on", "sendOn"},
								 std::pair{"preFader", "sendPreFader"}})
							if (send.contains(key))
							{
								recordTouchedParameter(project, channel, {{"type", type}, {"number", send.at("send")}});
								touched = true;
							}
				if (parameters.contains("directRouting") && parameters.at("directRouting").contains("routes"))
					for (const Json& route : parameters.at("directRouting").at("routes"))
						if (route.contains("active"))
						{
							recordTouchedParameter(
								project, channel, {{"type", "directRoute"}, {"number", route.at("slot")}});
							touched = true;
						}
				if (sectionsBefore)
				{
					const auto changed = project.channels.find(channel);
					if (changed != project.channels.end())
						for (const processors::ParameterInfo& info : stripParameters())
						{
							if (isSurroundPan(info.id))
								continue; // pre, eq and dynamics
							if (stripValue(*sectionsBefore, info.id) == stripValue(changed->second.sections, info.id))
								continue;
							recordTouchedParameter(project, channel, {{"type", "strip"}, {"parameter", info.id}});
							touched = true;
						}
				}
				if (touched)
					context.emit("automation.touched", touchedParametersJson());
				// A parameter change on a write-enabled lane while playback runs is written as a point of the
				// lane's write pass (reference manual p. 871).
				if (before)
					writeChangedChannelAutomation(project, context, parameters, *before);
				const SwitchedRoutes switched =
					actives.empty() ? SwitchedRoutes{} : switchedRoutes(parameters.at("directRouting"));
				writeDirectRouteSwitches(project, context, actives, switched.named, switched.on);
				// The control released (released: the mouse button up): a lane a jump punched out while its
				// control was held writes again from the next touch, and in touch mode the release punches a
				// running pass out (p. 894).
				if (parameters.value("released", false))
					releaseChangedChannelAutomation(project, context, parameters);
				return result;
			});

		add(engine,
			{"channel.deactivateAll", 1,
				"Turns a state off on every channel, as the mixer toolbar's Deactivate All Mute, Solo and Listen "
				"States buttons do: mute, solo (with solo defeat) or listen. One undo step. Returns the channels "
				"that changed, and the folders without a group channel whose own mute or solo (track.set) it turned "
				"off.",
				objectSchema({{"state", enumSchema({"mute", "solo", "listen"})}}, {"state"}),
				Json{{"type", "object"},
					{"properties",
						{{"channels", {{"type", "array"}, {"items", idSchema}}},
							{"tracks", {{"type", "array"}, {"items", idSchema}}}}},
					{"required", {"channels", "tracks"}}},
				false},
			deactivateAll);

		add(engine,
			{"media.add", 1,
				"Adds an audio file, or a video file with no audio stream (as the project's sample rate, 0 channels "
				"and length 0). Its sample rate, channel count and length in sample frames (at most 2^48) are read "
				"from the file, or taken as given, for a file that is still being recorded. With copy, a file "
				"from outside the project folder is also copied into its media folder (see project.location), "
				"which the project must have. The copy runs as a job, returned as job (null without one), with the "
				"result that media.prepareArchive's job has: the media file is added at once where it is, and when the "
				"copy is done it is pointed at the copy as an undo step of its own.",
				objectSchema({{"path", stringSchema}, {"sampleRate", numberSchema}, {"channels", integerSchema},
								 {"length", integerSchema}, {"copy", booleanSchema}},
					{"path"}),
				{{"type", "object"},
					{"properties", {{"media", {{"type", "object"}}}, {"job", nullable(Jobs::schema())}}},
					{"required", {"media", "job"}}},
				false},
			[this, &jobs](Project& project, CommandContext& context)
			{
				const std::filesystem::path mediaFolder = this->mediaFolder();
				Json result = addMedia(project, context, mediaFolder);
				result["job"] = nullptr;
				const MediaFile& media = project.media.at(result.at("media").at("id").get<ObjectId>());
				if (context.parameters().value("copy", false) && !isInside(media.path, mediaFolder.parent_path()))
					result["job"] = startMediaCopy(jobs, "media.add", {MediaCopy{media.id, media.path, {}, {}}},
						mediaFolder, "Copy media file into the project", m_openedRevision);
				return result;
			});
		add(engine,
			{"media.relink", 1,
				"Points media files at other files, such as copies, as one undo step. Each new file must be an audio "
				"file with sample frames and the media file's sample rate and channel count; the media file takes its "
				"length. A media file a video event plays takes a new file with a video stream whose frames go past "
				"every event's offset, and a video file without audio (0 channels) takes one with a video stream. Clip "
				"fades, warp data, hitpoints, regions and audio events that extend past a shorter file's "
				"end are trimmed to it or removed if they no longer fit. Events' slice origins and both quantize "
				"reset timings are trimmed too, in every track version, so resetting stays within the file. An entry "
				"with from applies only if the media file is still there and still points at from; one with length "
				"only if its new file can be read, fits, has that many sample frames (not none) and, for a video "
				"event's "
				"media, the video frames its events need; otherwise it is skipped. With "
				"project, every entry is skipped unless that project is still open (project.revision's project). "
				"Returns the media files it relinked and the ones it skipped.",
				objectSchema({{"files",
								  arraySchema(objectSchema({{"media", idSchema}, {"path", stringSchema},
															   {"from", stringSchema}, {"length", integerSchema}},
									  {"media", "path"}))},
								 {"project", integerSchema}},
					{"files"}),
				{{"type", "object"},
					{"properties", {{"relinked", arraySchema(idSchema)}, {"skipped", arraySchema(idSchema)}}},
					{"required", {"relinked", "skipped"}}},
				false},
			[this](Project& project, CommandContext& context)
			{ return relinkMedia(project, context, m_openedRevision); });
		addControl(engine,
			{"media.convert", 2,
				"Converts a media file to another sample rate (by default the project's), writes the result to path as "
				"a 32-bit float WAV file and adds it as a new media file. path must not be one of the project's media "
				"files, nor one a running conversion writes. Runs as a job, off the command thread: returns the job at "
				"once, job.progress says how far the conversion is, and job.cancel stops it. Once it finishes the "
				"media file is added as one undo step (\"Convert media file\"); a cancelled or failed conversion "
				"changes nothing and removes only a file it created. job.result is {media}.",
				objectSchema(
					{{"media", idSchema}, {"path", stringSchema}, {"sampleRate", numberSchema}}, {"media", "path"}),
				{{"type", "object"}, {"properties", {{"job", Jobs::schema()}}}, {"required", {"job"}}}, false},
			[this, &jobs](CommandContext& context)
			{ return startConvertMedia(project(), jobs, m_openedRevision, context); });
		addEdit(engine,
			{"media.finishConvert", 1,
				"Internal Convert media job edit: adds the converted file as a media file, as one undo step named "
				"Convert media file. Engine-posted work only; clients use media.convert.",
				objectSchema(
					{{"media", idSchema}, {"from", stringSchema}, {"path", stringSchema}}, {"media", "from", "path"}),
				resultSchema({"media"}), false},
			"Convert media file",
			[](Project& project, CommandContext& context)
			{
				require(context.internal(), "only a Convert media job can finish it");
				return finishConvertMedia(project, context);
			});
		add(engine,
			{"media.stretch", 1,
				"Time-stretches and pitch-shifts a media file, writes the result to path as a 32-bit float WAV file "
				"and adds it as a new media file; path must not be one of the project's media files. ratio is the new "
				"length over the old one, from 0.1 to 10, or 100 with the presets spectral and smear (default 1: "
				"unchanged); semitones and cents shift the pitch, together within 48 semitones either way (default 0). "
				"preset picks the algorithm: quality (default) and efficient for any material, drums, plucked, pads, "
				"vocals, mix and solo tuned for kinds of material at a lower CPU cost, spectral and smear. " +
					std::string(g_stretchParametersText) +
					"formants keeps the spectral "
					"envelope when the pitch shifts, e.g. for voices. mode offline (default) analyzes the whole file "
					"first "
					"for the best result; realtime processes it the way playback does, with ratios from 0.25 to 4 and "
					"pitch "
					"shifts within 24 semitones, but for the spectral presets, which are the same in both.",
				objectSchema(
					{{"media", idSchema}, {"path", stringSchema}, {"ratio", numberSchema}, {"semitones", numberSchema},
						{"cents", numberSchema}, {"preset", enumSchema(dsp::stretchPresetNames())},
						{"formants", booleanSchema}, {"window", numberSchema}, {"smear", numberSchema},
						{"formantShift", numberSchema}, {"mode", enumSchema(dsp::stretchModeNames())}},
					{"media", "path"}),
				resultSchema({"media"}), false},
			stretchMedia);
		add(engine,
			{"media.remove", 1, "Removes an audio file that no clip or video event uses.",
				objectSchema({{"media", idSchema}}, {"media"}), noResult, false},
			removeMedia);
		add(engine,
			{"clip.add", 1, "Adds a clip that plays an audio file; it is named after the file unless a name is given.",
				objectSchema({{"media", idSchema}, {"name", stringSchema}}, {"media"}), resultSchema({"clip"}), false},
			addClip);
		add(engine,
			{"clip.remove", 1, "Removes a clip that no audio event or sampler track uses.",
				objectSchema({{"clip", idSchema}}, {"clip"}), noResult, false},
			removeClip);

		add(engine,
			{"audioEvent.add", 1,
				"Adds an audio event that plays a section of a clip on an audio track. position is in the track's time "
				"base (ticks or samples), at most the longest project's end: 2^48 samples, or as many ticks as that "
				"lasts at the tempo. offset and length are in the clip's sample frames, length defaulting to the rest "
				"of the clip. volume is in dB, from -144 to 6 (default 0); a muted event doesn't play. A track plays "
				"one event at a time: where events overlap, the one added last plays, unless they crossfade; "
				"event.toFront brings another one to the front. snapPoint is where in the clip (its sample frames) "
				"the event snaps, inside it; null or left out: its start. lane puts it on that lane of the track, "
				"from 0 (default), as event.set does. part puts it into that audio part of the track, where lane is "
				"one of the part's lanes; position still counts from the project's start. globalTranspose follow "
				"(the default) or independent says whether the project root key and the transpose track transpose "
				"it, as audioEvent.set does.",
				objectSchema(
					{{"track", idSchema}, {"clip", idSchema}, {"position", integerSchema}, {"offset", integerSchema},
						{"length", integerSchema}, {"volume", numberSchema}, {"mute", booleanSchema},
						{"snapPoint", Json{{"type", {"integer", "null"}}}}, {"lane", laneSchema}, {"part", idSchema},
						{"globalTranspose", enumSchema({"follow", "independent"})}},
					{"track", "clip", "position"}),
				resultSchema({"event"}), false},
			addAudioEvent);
		add(engine,
			{"audioEvent.set", 1,
				"Changes an audio event's position, clip, offset, length, volume (dB) or mute, or how global "
				"transposition shifts its pitch in real time (#1368), as midiPart.set's do a MIDI part's: rootKey is "
				"its root key (\"\" for none, C, C# and so on to B), which the project root key transposes it to "
				"(project.set rootKey); globalTranspose follow (the default) or independent says whether the project "
				"root key and the transpose track transpose it (transpose.add). transpose is its own Transpose in "
				"semitones, -24 to 24, which adds to global transposition as a MIDI part's does, also while it is "
				"independent (#1555). Its audio file stays as it is. position is at most the longest project's end "
				"(see audioEvent.add).",
				objectSchema(
					{{"event", idSchema}, {"clip", idSchema}, {"position", integerSchema}, {"offset", integerSchema},
						{"length", integerSchema}, {"volume", numberSchema}, {"mute", booleanSchema},
						{"rootKey", enumSchema(rootKeyNames())},
						{"globalTranspose", enumSchema({"follow", "independent"})}, {"transpose", integerSchema}},
					{"event"}),
				resultSchema({"event"}), false},
			[this](Project& project, CommandContext& context)
			{ return setAudioEvent(project, context, m_automationSettings.followsEvents); });
		add(engine,
			{"audioEvent.remove", 1, "Removes an audio event.", objectSchema({{"event", idSchema}}, {"event"}),
				noResult, false},
			removeAudioEvent);

		add(engine,
			{"audioPart.add", 1,
				"Adds an empty audio part to an audio track (reference manual p. 250): a container of audio events, "
				"which play only within it and move, copy, split and glue with it through the event commands. position "
				"and length are in the track's time base, each at most the longest project's end (see audioEvent.add); "
				"name defaults to the track's. event.toPart puts events into a part, event.dissolvePart takes them out "
				"again. lane puts it on that lane of the track, from 0 (default), as event.set does.",
				objectSchema({{"track", idSchema}, {"position", integerSchema}, {"length", integerSchema},
								 {"name", stringSchema}, {"lane", laneSchema}},
					{"track", "position", "length"}),
				resultSchema({"part"}), false},
			addAudioPart);
		add(engine,
			{"midiPart.add", 1,
				"Adds a MIDI part to a MIDI or instrument track. position and length are in the track's time base: "
				"ticks on musical tracks, 1,720,320 to the quarter note, samples on linear ones, each at most the "
				"longest project's end (see audioEvent.add). lane puts it on that lane of the track, from 0 (default), "
				"as event.set does. pattern makes it a pattern event (#181), which plays that pattern (pattern.add) "
				"from its start over and over instead of its notes; a pattern of another track plays as its copy on "
				"the part's track (pattern.add), which the result names. byEventType makes it the part the track's "
				"Event Type draws (track.set eventType, reference manual p. 251), as the event display does: without "
				"pattern, on a track whose eventType is pattern, a pattern event of the track's first pattern, or "
				"of a new one (pattern.add) if it has none.",
				objectSchema({{"track", idSchema}, {"position", integerSchema}, {"length", integerSchema},
								 {"name", stringSchema}, {"lane", laneSchema}, {"pattern", idSchema},
								 {"byEventType", booleanSchema}},
					{"track", "position", "length"}),
				resultSchema({"part"}), false},
			[this](Project& project, CommandContext& context)
			{
				Json result = addMidiPart(project, context);
				const Json& parameters = context.parameters();
				const ObjectId track = result.at("part").at("track").get<ObjectId>();
				if (!parameters.value("byEventType", false) || parameters.contains("pattern") ||
					!project.trackById.at(track).patternEvents)
					return result;
				// The track's first pattern (ids grow), else a new one (reference manual p. 934).
				const ObjectId part = result.at("part").at("id").get<ObjectId>();
				const auto first = std::find_if(project.patterns.begin(), project.patterns.end(),
					[track](const auto& entry) { return entry.second.track == track; });
				if (first == project.patterns.end())
					runEdit("pattern.add", project, {{"part", part}}, context);
				else
					runEdit("midiPart.set", project, {{"part", part}, {"pattern", first->first}}, context);
				return Json{{"part", toJson(project.midiParts.at(part))}};
			});
		add(engine,
			{"midiPart.set", 1,
				"Changes a MIDI part's name, position or length (each at most the longest project's end, see "
				"audioEvent.add), or how its notes play: transpose (semitones) and velocity (added to MIDI 1.0 "
				"velocities), each -127 to 127. Velocity adds to the track's MIDI modifiers (channel.set modifiers), "
				"also while they are bypassed; transpose adds to what each note plays with, folded into the octave "
				"range together with global transposition while the part follows it (transpose.setTrack keepInOctave). "
				"The notes themselves stay as they are. rootKey is the part's root key (\"\" for none, C, C# and so on "
				"to B), which the project root key transposes it to (project.set rootKey); globalTranspose follow (the "
				"default) or independent says whether the project root key and the transpose track transpose it "
				"(transpose.add). pattern is the pattern a pattern event plays (pattern.add, #181), 0 for an ordinary "
				"part: another one plays from the part's start, and one of another track as its copy on the part's "
				"track, which the result names.",
				objectSchema({{"part", idSchema}, {"name", stringSchema}, {"position", integerSchema},
								 {"length", integerSchema}, {"transpose", integerSchema}, {"velocity", integerSchema},
								 {"rootKey", enumSchema(rootKeyNames())},
								 {"globalTranspose", enumSchema({"follow", "independent"})}, {"pattern", idSchema}},
					{"part"}),
				resultSchema({"part"}), false},
			[this](Project& project, CommandContext& context)
			{ return setMidiPart(project, context, m_automationSettings.followsEvents); });
		add(engine,
			{"midiPart.remove", 1, "Removes a MIDI part with its notes and controllers.",
				objectSchema({{"part", idSchema}}, {"part"}), noResult, false},
			removeMidiPart);

		const Json note = objectSchema(
			{{"position", integerSchema}, {"length", integerSchema}, {"pitch", integerSchema},
				{"velocity", numberSchema}, {"releaseVelocity", numberSchema}, {"channel", integerSchema},
				{"probability", numberSchema}, {"velocityVariance", numberSchema}, {"voice", integerSchema},
				{"mute", booleanSchema}, {"articulations", arraySchema(stringSchema)},
				{"mutedArticulations", arraySchema(stringSchema)}, {"lyric", lyricSchema()},
				{"expressions", expressionsSchema()}, {"releaseLength", integerSchema}},
			{"position", "length", "pitch", "velocity"});
		add(engine,
			{"note.add", 1,
				"Adds notes to a MIDI part: position from the part's start and length in ticks, each at most the "
				"longest project's end (see audioEvent.add), pitch 0-127, velocity 0-1, release (note-off) velocity "
				"0-1 (default 0.5), MIDI channel 0-15 (default 0), play probability 0-1, the chance that the note "
				"plays (default 1), and velocity variance -1 to 1, the share by which playback raises (positive) or "
				"lowers (negative) its velocity at most (default 0); voice, -1 for none (the default) or 0 soprano to "
				"3 bass, the voice of the chord track's voicing that Assign Voices to Notes gives the note (p. 1342); "
				"mute, true for a note that doesn't play (the mute "
				"tool's, default false). articulations are the attributes of the track's articulation map "
				"(articulationMap.add) that the note has, by name, and mutedArticulations those of them that are "
				"muted, as the mute tool mutes them: they select no sound slot. lyric is its syllable {text, hyphen, "
				"extender, language, phonemes} (#1860; lyrics.set types it): hyphen joins it to the next syllable of "
				"the word, extender holds an earlier syllable over the note. expressions are its per-note "
				"expression: points {type, position, value}, position in ticks from the note's start (at most "
				"the longest project's end, also past the note's end), type "
				"volume (a linear gain 0-4), pan (0-1, 0.5 the center), tuning (semitones, -120 to 120), vibrato, "
				"expression, brightness or pressure (0-1). MIDI kinds cc0-cc127, pitchBend, aftertouch and "
				"polyPressure take values 0-1, with pitchBend centered at 0.5, and play as MIDI on the note's channel. "
				"releaseLength (default 0) is its release phase in ticks (reference manual p. 1313): for so long "
				"after its end, its points still play while it fades.",
				objectSchema({{"part", idSchema}, {"notes", arraySchema(note)}}, {"part", "notes"}),
				{{"type", "object"}, {"properties", {{"notes", {{"type", "array"}}}}}, {"required", {"notes"}}}, false},
			addNotes);
		add(engine,
			{"note.remove", 1, "Removes notes from a MIDI part.",
				objectSchema({{"part", idSchema}, {"notes", arraySchema(idSchema)}}, {"part", "notes"}), noResult,
				false},
			[](Project& project, CommandContext& context)
			{ return removeFromPart(project, context, &MidiPart::notes, "notes", "note"); });

		const Json controller = objectSchema(
			{{"position", integerSchema},
				{"type",
					enumSchema({"controller", "pitchBend", "channelPressure", "polyPressure", "program", "sysEx",
						"articulation", "registered", "assignable", "text", "lyrics", "smf", "dynamics"})},
				{"number", integerSchema}, {"value", numberSchema}, {"channel", integerSchema}, {"bank", integerSchema},
				{"data", arraySchema(integerSchema)}, {"articulation", stringSchema}, {"reset", booleanSchema},
				{"text", stringSchema}, {"dynamics", stringSchema}, {"muted", booleanSchema},
				{"curve", enumSchema({"step", "ramp"})}, {"bend", numberSchema}},
			{"position"});
		add(engine,
			{"controller.add", 1,
				"Adds controller events to a MIDI part: position from the part's start in ticks, MIDI channel 0-15 "
				"(default 0). type (default controller) says what else an event has: controller: number 0-127 and "
				"value 0-1; pitchBend: value 0-1, 0.5 is no bend; channelPressure: value; polyPressure: number (the "
				"pitch) and value; program: number (the program) and optionally bank 0-16383; sysEx: data, the "
				"message's bytes from 0xF0 to 0xF7; articulation: a direction of the track's articulation map "
				"(articulationMap.add), articulation its name and reset (default false) whether it ends the "
				"directions of its group instead; it plays nothing itself, and a muted one selects no sound slot. "
				"registered and assignable: MIDI 2.0's registered (RPN) and assignable (NRPN) controllers, number "
				"0-16383 (bank * 128 + index) and value 0-1; they play as the MIDI 1.0 control changes of their "
				"parameter number and data entry. text and lyrics: a MIDI file's text and lyrics meta events, text "
				"their text; smf: any other meta event of a MIDI file, number its meta type 0-127 (not 47, the end of "
				"track) and data its bytes 0-255 (default none). These three have no channel and play nothing; "
				"midiFile.export writes all three, midiFile.import reads text and lyrics only. dynamics: a dynamics "
				"symbol (reference manual pp. 1177-1179), dynamics one of pppp, ppp, pp, p, mp, mf, f, ff, fff and "
				"ffff; it has no channel, holds until the part's next one and plays as its track's dynamics mapping "
				"says (track.set dynamicsMapping). A pitchBend event "
				"snaps to its track's semitones grid (track.set pitchbendGrid) while the track has Snap Pitchbend "
				"Events on (reference manual pp. 1173-1176). curve (default the user setting midi.newControllerEvents) "
				"says how a control change, pitch bend, channel pressure, poly pressure or registered or assignable "
				"controller event changes from the previous event of its lane: step keeps that value until it, ramp "
				"goes "
				"gradually there (reference manual pp. 1159, 1181-1182); bend (-1 to 1, default 0, straight) turns "
				"a ramp into a curve (p. 1182): positive bulges toward higher values, negative toward lower ones, "
				"whichever way the ramp goes, and is kept while the event is a step. muted "
				"(default false) says whether the mute tool muted an event (reference manual p. 1255): a muted event "
				"plays nothing.",
				objectSchema({{"part", idSchema}, {"controllers", arraySchema(controller)}}, {"part", "controllers"}),
				{{"type", "object"}, {"properties", {{"controllers", {{"type", "array"}}}}},
					{"required", {"controllers"}}},
				false},
			addControllers);
		add(engine,
			{"controller.remove", 1, "Removes controller events from a MIDI part.",
				objectSchema({{"part", idSchema}, {"controllers", arraySchema(idSchema)}}, {"part", "controllers"}),
				noResult, false},
			[](Project& project, CommandContext& context)
			{ return removeFromPart(project, context, &MidiPart::controllers, "controllers", "controller"); });

		registerMidiEditCommands(engine);
		registerMarkerCommands(engine);
		registerVideoCommands(engine);
		registerArrangerCommands(engine);
		registerTransposeCommands(engine);
		registerChordCommands(engine);
		registerChordPadCommands(engine);
		registerTempoCommands(engine);
		registerSignatureCommands(engine);
		registerAutomationCommands(engine);
		registerParameterCommands(engine);
		registerAutomationValueCommands(engine);
		registerQuickControlCommands(engine);
		registerSlotCommands(engine);
		midi::registerQuantizeCommands(*this, engine);
		registerAudioQuantizeCommands(*this, engine);
		midi::registerFunctionCommands(*this, engine);
		midi::registerLogicalCommands(*this, engine);
		registerProjectRuleCommands(*this, engine);
		metronome::registerMetronomeCommands(*this, engine);
		midi::registerControllerLaneCommands(*this, engine);
		registerMidiFileCommands(engine);
		registerAudioFileCommands(engine, jobs);
		registerRecordingCommands(engine, jobs);
		registerSelectionCommands(engine);
		registerRenderCommands(engine);
		registerAdmCommands(*this, engine);
		registerExportQueueCommands(*this, engine);
		registerMixdownResultCommand(*this, engine);
		registerPoolCommands(engine, jobs);
		registerFadeCommands(engine);
		registerVolumeCurveCommands(*this, engine);
		registerEventEditCommands(engine);
		registerLaneCommands(*this, engine);
		registerFolderPartCommands(*this, engine);
		registerSnapCommands(*this, engine);
		registerNudgeCommands(*this, engine);
		registerMixerCommands(*this, engine);
		registerWorkspaceCommands(*this, engine);
		registerLinkGroupCommands(*this, engine);
		registerTrackVersionCommands(*this, engine);
		midi::registerDrumMapCommands(*this, engine);
		midi::registerArticulationMapCommands(*this, engine);
		midi::registerPatternCommands(*this, engine);
		registerChannelSettingsCommands(*this, engine);
		registerLatencyCommands(*this, engine);
		registerStripPresetCommands(*this, engine);
		registerTrackPresetCommands(*this, engine);
		registerEditorCommands(*this, engine);
		registerSampleEditorCommands(*this, engine);
		registerOfflineProcessingCommands(*this, engine);
		registerExtensionCommands(*this, engine);
		registerTrackExtensionCommands(*this, engine);
		m_extensionEditors = std::make_unique<ExtensionEditors>(*this, engine);
		registerBounceCommands(*this, engine);
		registerHarmonyVoiceCommands(*this, engine);
		registerSamplerCommands(*this, engine);
		registerDrumCommands(*this, engine);
		registerLayeredCommands(*this, engine);
		registerModulatorCommands(*this, engine);
		registerHitpointCommands(*this, engine, jobs);
		registerPitchSegmentCommands(*this, engine, jobs);
		registerWarpCommands(engine);
		registerTimeWarpCommands(*this, engine);
		registerAudioFunctionCommands(*this, engine, jobs);
		registerHistoryCommands(engine);
		registerMediaFolderCommands(engine, jobs);
		registerProjectFileCommands(engine, jobs);
	}

	void ProjectModel::registerAutomationCommands(Engine& engine)
	{
		const Json idSchema = {{"type", "integer"}};
		const Json numberSchema = {{"type", "number"}};
		const Json booleanSchema = {{"type", "boolean"}};
		const Json noResult = Json::object();
		const Json target = automationTargetSchema();
		const Json shape = enumSchema({"step", "linear", "curve"});
		const Json pointsResult = {
			{"type", "object"}, {"properties", {{"points", {{"type", "array"}}}}}, {"required", {"points"}}};

		add(engine,
			{"automationLane.add", 1,
				"Adds an automation lane to a track: the curve of one parameter. target.type says which: volume (the "
				"channel's fader, in dB), pan, panLeft and panRight (-1 to 1, see channel.set) on tracks with audio "
				"channels; mute (0 off, 1 on; a lane that plays overrides the mute button) on those and on MIDI "
				"tracks, whose notes and controllers it silences, ending the notes that sound; instrument, a parameter "
				"of an instrument track's built-in instrument, or on a MIDI track routed to an instrument track or a "
				"rack return (channel.set output) of the instrument it plays, which plays the lane on that "
				"instrument's channel (target.parameter, an id from processor.list, in its range); plugin, a parameter "
				"of the built-in plugin in one of the track's slots (target.slot and "
				"target.parameter, as parameter.list gives them, in its range; the lane goes when the plugin is "
				"removed or moves to another channel); strip, a parameter of the channel strip's sections on tracks "
				"with audio channels (target.parameter, as parameter.list gives them: the pre section's gain, phase "
				"and cut filters, the equalizer, the strip's other modules and the surround panner's and "
				"Ambisonics decoder's settings, in their ranges; switches and stepped choices have step curves); "
				"midiEffect, a parameter of the MIDI "
				"effect in one of the track's "
				"MIDI slots on MIDI and instrument tracks (target.number, 0-3 the MIDI inserts and 4-7 the MIDI "
				"sends, and target.parameter, an id from midiEffect.list, in its range; the lane goes when the slot "
				"gets another effect); controller (target.number 0-127), pitchBend (0.5 is no bend), "
				"channelPressure and polyPressure (target.number the pitch, 0-127), all 0 to 1, on MIDI and "
				"instrument tracks, with target.channel 0-15 (default 0). "
				"sendLevel is an audio send level in dB, with target.number 1-16. sendOn and sendPreFader are stepped "
				"send controls, 0 off/post-fader and 1 on/pre-fader, with target.number 1-16. directRoute is a stepped "
				"direct routing destination switch of an audio channel, 0 off and 1 on, with target.number the slot "
				"1-8. On/off switches always latch, whatever the write mode. "
				"A track has one lane per target. read (default true): the curve plays; without it, or without points, "
				"the parameter keeps its static value. write (default false): parameter changes on the lane's target "
				"while playback runs are written as points of a write pass at the project cursor (see automation.set's "
				"writeMode and automation.punchOut). suspendRead and suspendWrite (default false) suspend the reading "
				"and the writing of this lane (reference manual pp. 892-893): a suspended lane doesn't play, and "
				"punches "
				"out of a running write pass. On a track whose channel is in a link group that links the automation "
				"read/write (linkGroup.add), read also goes on to the linked channels' lanes for the same target, "
				"unless linked is false. Instead of a track, bus is an input or output bus (#2339), which has lanes "
				"of its fader's volume (target.type volume, in dB), of strip parameters, of the parameters of the "
				"plugins in its slots (target.type plugin, target.slot "
				"and target.parameter, as parameter.list names them; a top-level bus has slots, #3045) and, on a "
				"top-level output bus, of its direct routing switches (directRoute): its pre, equalizer and strip "
				"sections (target.type strip and target.parameter); the lane has track 0 and bus set, and plays on "
				"the bus before its fader. Its points are musical (ticks).",
				objectSchema({{"track", idSchema}, {"bus", idSchema}, {"target", target}, {"read", booleanSchema},
								 {"write", booleanSchema}, {"suspendRead", booleanSchema},
								 {"suspendWrite", booleanSchema}, {"linked", booleanSchema}},
					{"target"}),
				resultSchema({"lane"}), false},
			addAutomationLane);
		add(engine,
			{"automationLane.set", 1,
				"Changes an automation lane: read, write, suspendRead and suspendWrite (see automationLane.add), and "
				"linked, which on a track whose channel is in a link group that links the automation read/write "
				"(linkGroup.add) passes read on to the linked channels' lanes for the same target. Turning write off, "
				"or suspending the writing, punches a running write pass out (reference manual pp. 885, 892-893). trim "
				"replaces the trim curve of a volume lane (reference manual p. 888), which write passes in trim mode "
				"write and which the lane keeps apart from its points until it is frozen (automation.freezeTrim): "
				"points as automationPoint.add takes them, without terminators, whose values are changes in dB, at "
				"most the fader's whole range either way. The lane plays its points with the trim curve's values "
				"added, 0 before its first point and its last point's value after its last one.",
				objectSchema(
					{{"lane", idSchema}, {"read", booleanSchema}, {"write", booleanSchema},
						{"suspendRead", booleanSchema}, {"suspendWrite", booleanSchema}, {"linked", booleanSchema},
						{"trim",
							arraySchema(objectSchema({{"position", idSchema}, {"value", numberSchema}, {"shape", shape},
														 {"curve", numberSchema}},
								{"position", "value"}))}},
					{"lane"}),
				resultSchema({"lane"}), false},
			[this](Project& project, CommandContext& context)
			{
				const Json& parameters = context.parameters();
				const AutomationLane& lane =
					find(project.automation, parameters.at("lane").get<ObjectId>(), "automation lane");
				const bool punchesOut = (parameters.contains("write") && !parameters.at("write").get<bool>() &&
											lane.write && !writesEverything(project, lane)) ||
					(parameters.contains("suspendWrite") && parameters.at("suspendWrite").get<bool>() &&
						!lane.suspendWrite);
				Json result = setAutomationLane(project, context);
				if (punchesOut)
					endPassOfLane(project, context, lane.id);
				return result;
			});
		add(engine,
			{"automationLane.remove", 1, "Removes an automation lane with its points.",
				objectSchema({{"lane", idSchema}}, {"lane"}), noResult, false},
			removeAutomationLane);
		add(engine,
			{"automationLane.list", 1,
				"The automation lanes of a track, or of every track in track order, with their points sorted by "
				"position; with bus, those of an input or output bus (project.get's automation has all lanes).",
				objectSchema({{"track", idSchema}, {"bus", idSchema}}),
				{{"type", "object"}, {"properties", {{"lanes", {{"type", "array"}}}}}, {"required", {"lanes"}}}, true},
			[](Project& project, CommandContext& context) { return listAutomationLanes(project, context); });

		// Whether an automationPoint command edits the lane's trim curve instead of its points: with Trim on for the
		// lane's track, as automation.set's trim or the track's own say, all editing affects the trim curve of a volume
		// lane (reference manual p. 888); trim in the parameters says it either way (#2485).
		const auto editsTrim = [this](const Project& project, const Json& parameters)
		{
			const AutomationLane& lane =
				find(project.automation, parameters.at("lane").get<ObjectId>(), "automation lane");
			const bool volume = lane.target.type == AutomationTargetType::Volume;
			const bool trim = parameters.contains("trim")
				? parameters.at("trim").get<bool>()
				: volume && lane.bus == 0 && inTrimMode(project.trackById.at(lane.track));
			require(!trim || volume, "only volume lanes have a trim curve");
			require(!trim || lane.bus == 0, "only a track's lane has a trim curve");
			return trim;
		};
		const Json point = objectSchema({{"position", idSchema}, {"value", numberSchema}, {"shape", shape},
											{"curve", numberSchema}, {"terminator", booleanSchema}},
			{"position", "value"});
		add(engine,
			{"automationPoint.add", 1,
				"Adds points to an automation lane: position in the track's time base (ticks on musical tracks, so "
				"automation follows tempo changes; samples on linear ones, so it keeps its time) and at most the "
				"longest project's end (see audioEvent.add), value in the target's unit, shape of the curve to the "
				"next point (step, linear or curve; default linear) and for curves the bend, curve, from -1 to 1 "
				"(above 0 the value moves fast at first). Mute and stepped parameters (parameter.list) have step "
				"curves: their points are steps with whole values. Before the first point the curve has its value, "
				"after the last point the last one's; points at one position make a jump. A ramp of volume moves the "
				"gain in a straight line. terminator (default false) ends the curve at the point: up to the next point "
				"the parameter has its static value, a gap. With virgin territory (automation.set) there are gaps "
				"before the first and after the last point too. With trim on (default while Trim is on for the lane's "
				"track, automation.set and track.set; only volume lanes have a trim curve), the points are the trim "
				"curve's instead, whose values are changes in dB as automationLane.set's trim takes them, and the "
				"lane's own points stay as they are (reference manual p. 888). The commands below work on the trim "
				"curve the same way.",
				objectSchema(
					{{"lane", idSchema}, {"points", arraySchema(point)}, {"trim", booleanSchema}}, {"lane", "points"}),
				pointsResult, false},
			[editsTrim](Project& project, CommandContext& context)
			{ return addAutomationPoints(project, context, editsTrim(project, context.parameters())); });
		const Json change = objectSchema({{"id", idSchema}, {"position", idSchema}, {"value", numberSchema},
											 {"shape", shape}, {"curve", numberSchema}, {"terminator", booleanSchema}},
			{"id"});
		add(engine,
			{"automationPoint.set", 1,
				"Changes points of an automation lane: their position, at most the longest project's end (see "
				"audioEvent.add), value, shape, curve or terminator (see automationPoint.add, also for trim).",
				objectSchema(
					{{"lane", idSchema}, {"points", arraySchema(change)}, {"trim", booleanSchema}}, {"lane", "points"}),
				pointsResult, false},
			[editsTrim](Project& project, CommandContext& context)
			{ return setAutomationPoints(project, context, editsTrim(project, context.parameters())); });
		add(engine,
			{"automationPoint.remove", 1,
				"Removes points from an automation lane, or with trim from its trim curve (see automationPoint.add).",
				objectSchema({{"lane", idSchema}, {"points", arraySchema(idSchema)}, {"trim", booleanSchema}},
					{"lane", "points"}),
				noResult, false},
			[editsTrim](Project& project, CommandContext& context)
			{ return removeAutomationPoints(project, context, editsTrim(project, context.parameters())); });
		add(engine,
			{"automationPoint.duplicate", 1,
				"Copies points of an automation lane, each changed as automationPoint.set changes it, for example to "
				"another position, and leaves the originals. The copies replace the lane's points from the first "
				"copy's position to the last one's, both included, also originals there (reference manual p. 878). "
				"Emits automationLane.changed and returns the copies. The clipboard stays as it is.",
				objectSchema(
					{{"lane", idSchema}, {"points", arraySchema(change)}, {"trim", booleanSchema}}, {"lane", "points"}),
				pointsResult, false},
			[editsTrim](Project& project, CommandContext& context)
			{ return duplicateAutomationPoints(project, context, editsTrim(project, context.parameters())); });

		// Cut, Copy and Paste of automation points (#2876), with a clipboard of their own.
		Json copiedLane =
			objectSchema({{"lane", idSchema}, {"points", arraySchema(idSchema)}, {"trim", booleanSchema}}, {"lane"});
		const Json copyParameters = objectSchema({{"lanes", arraySchema(copiedLane)}}, {"lanes"});
		copiedLane["properties"]["start"] = idSchema;
		copiedLane["properties"]["end"] = idSchema;
		const Json cutParameters = objectSchema({{"lanes", arraySchema(copiedLane)}}, {"lanes"});
		const Json copyResult = objectSchema(
			{{"lanes", idSchema}, {"points", idSchema}, {"stepped", booleanSchema}, {"trim", booleanSchema}},
			{"lanes", "points", "stepped", "trim"});
		const std::string copyText =
			"of lanes, each those given in points (ids) or all of them, with trim those of its trim curve (see "
			"automationPoint.add), for automationPoint.paste. They have a clipboard of their own, apart from "
			"range.copy's and automation.copy's, which a new or loaded project empties. Returns how many lanes and "
			"points it copied and whether all of them are a step curve's (stepped) or a trim curve's (trim), which the "
			"event automationPoint.copied has too.";
		addControl(engine,
			{"automationPoint.copy", 1, "Copies automation points " + copyText + " Changes nothing in the project.",
				copyParameters, copyResult, false},
			[this, editsTrim](CommandContext& context)
			{
				m_pointClipboard = std::make_shared<const AutomationPointClipboard>(
					copyPoints(m_project, context.parameters(), editsTrim));
				Json result = pointClipboardInfo(*m_pointClipboard);
				context.emit("automationPoint.copied", result);
				return result;
			});
		add(engine,
			{"automationPoint.cut", 1,
				"Removes automation points and copies them: points " + copyText +
					" With start and end (project samples), which go together, a lane's curve between them is cut out "
					"as "
					"automation.delete cuts it, with a gap there with virgin territory, for the points of a range "
					"selected on an automation track.",
				cutParameters, copyResult, false},
			[this, editsTrim](Project& project, CommandContext& context)
			{
				AutomationPointClipboard clipboard = copyPoints(project, context.parameters(), editsTrim);
				std::map<ObjectId, Json> ranges; // automation.delete's parameters, by lane
				for (const Json& item : context.parameters().at("lanes"))
				{
					require(item.contains("start") == item.contains("end"), "give both start and end, or neither");
					if (item.contains("start"))
						ranges[item.at("lane").get<ObjectId>()] = {{"lanes", Json::array({item.at("lane")})},
							{"start", item.at("start")}, {"end", item.at("end")}};
				}
				for (const AutomationPointClipboard::Lane& copied : clipboard.lanes)
				{
					AutomationLane* lane = laneOf(project, copied.owner, copied.target);
					if (lane == nullptr || ranges.count(lane->id) != 0)
						continue;
					for (const AutomationPoint& point : copied.points)
						editedPoints(*lane, copied.trim).erase(point.id);
					context.emit("automationLane.changed", {{"lane", toJson(*lane)}});
				}
				for (const auto& [lane, range] : ranges)
					runEdit("automation.delete", project, range, context);
				Json result = pointClipboardInfo(clipboard);
				m_pointClipboard = std::make_shared<const AutomationPointClipboard>(std::move(clipboard));
				context.emit("automationPoint.copied", result);
				return result;
			});
		add(engine,
			{"automationPoint.paste", 1,
				"Pastes the points that automationPoint.copy or automationPoint.cut copied, the earliest at position "
				"(project samples, default the project cursor) and the others as far after it as they were: in ticks "
				"from musical tracks and busses, in time from linear ones, whatever the time base they land in. They "
				"go onto the lanes they came from, one that is gone being added again, or, copied from one lane, onto "
				"lane or target (a parameter of a track or bus, {track, target} or {bus, target} as automationLane.add "
				"takes them, whose lane is added if it has none), which may be another parameter: volume and send "
				"levels keep their decibels, other values their place between the parameter's minimum and maximum. A "
				"step curve takes only a step curve's points and a ramp curve only a ramp curve's. In each lane they "
				"replace the points from the first "
				"pasted one's position to the last one's, both included; the curve then runs from the points before "
				"them to the first and from the last, by its shape, to those after them. Points of a trim curve go "
				"into a volume lane's trim curve, others into the lane's own points, with Trim on or off. A paste "
				"past the longest project's end (see audioEvent.add) is refused. Emits automationLane.changed. "
				"Returns the lanes, each with the pasted points' ids.",
				objectSchema({{"position", idSchema}, {"lane", idSchema},
					{"target",
						objectSchema({{"track", idSchema}, {"bus", idSchema}, {"target", target}}, {"target"})}}),
				objectSchema({{"lanes",
								 arraySchema(objectSchema(
									 {{"lane", idSchema}, {"points", arraySchema(idSchema)}}, {"lane", "points"}))}},
					{"lanes"}),
				false},
			[this](Project& project, CommandContext& context)
			{ return pastePoints(project, context, m_pointClipboard); });

		// The automation settings (automation.get and automation.set). followsEvents, the write mode, trim and the
		// fill options of the Operations page (#122, reference manual pp. 884-891) are the user's, kept across
		// projects; virginTerritory, Suspend Read and Suspend Write (pp. 892-893) and the Settings page's options
		// (pp. 893-894) are the project's.
		const Json writeModeSchema = enumSchema({"touch", "latch", "crossover"});
		const Json groupsSchema =
			arraySchema(enumSchema({"volume", "pan", "eq", "dynamics", "sends", "inserts", "mute", "others"}));
		Json settingsProperties = {{"followsEvents", booleanSchema}, {"virginTerritory", booleanSchema},
			{"writeMode", writeModeSchema}, {"trim", booleanSchema}, {"fillToPunch", booleanSchema},
			{"fillToStart", booleanSchema}, {"fillToEnd", booleanSchema}, {"fillLoop", booleanSchema},
			{"fillGaps", booleanSchema}, {"showDataOnTracks", booleanSchema},
			{"continueOnTransportJump", booleanSchema}, {"revealOnWrite", booleanSchema},
			{"lastTouchedParameter", enumSchema({"off", "atTop", "nextAutomationTrack"})},
			{"returnTime", {{"type", "number"}, {"minimum", 0.0}, {"maximum", 10.0}}},
			{"reductionLevel", {{"type", "number"}, {"minimum", 0.0}, {"maximum", 100.0}}},
			{"spikeDetectionRange", {{"type", "number"}, {"minimum", 0.0}, {"maximum", 200.0}}},
			{"freezeTrim", enumSchema({"manually", "onPassEnd", "onLeavingTrimMode"})}, {"suspendRead", groupsSchema},
			{"suspendWrite", groupsSchema}};
		for (const FillSetting& fill : g_fillSettings)
			settingsProperties[fill.onceName] = booleanSchema;
		Json settingsResult = {{"type", "object"},
			{"properties",
				{{"followsEvents", booleanSchema}, {"virginTerritory", booleanSchema}, {"writeMode", writeModeSchema},
					{"trim", booleanSchema}, {"fillToPunch", booleanSchema}, {"fillToStart", booleanSchema},
					{"fillToEnd", booleanSchema}, {"fillLoop", booleanSchema}, {"fillGaps", booleanSchema},
					{"showDataOnTracks", booleanSchema}, {"continueOnTransportJump", booleanSchema},
					{"revealOnWrite", booleanSchema},
					{"lastTouchedParameter", enumSchema({"off", "atTop", "nextAutomationTrack"})},
					{"returnTime", {{"type", "number"}}}, {"reductionLevel", {{"type", "number"}}},
					{"spikeDetectionRange", {{"type", "number"}}}, {"freezeTrim", {{"type", "string"}}},
					{"writingLanes", {{"type", "array"}, {"items", idSchema}}},
					{"writingDeltas",
						arraySchema(
							objectSchema({{"lane", idSchema}, {"delta", {{"type", "number"}}}}, {"lane", "delta"}))}}},
			{"required",
				{"followsEvents", "virginTerritory", "writeMode", "trim", "fillToPunch", "fillToStart", "fillToEnd",
					"fillLoop", "fillGaps", "showDataOnTracks", "continueOnTransportJump", "revealOnWrite",
					"lastTouchedParameter", "returnTime", "reductionLevel", "spikeDetectionRange", "freezeTrim",
					"suspendRead", "suspendWrite", "writingLanes", "writingDeltas"}}};
		for (const char* name : {"suspendRead", "suspendWrite"})
			settingsResult["properties"][name] = groupsSchema;
		for (const FillSetting& fill : g_fillSettings)
		{
			settingsResult["properties"][fill.onceName] = booleanSchema;
			settingsResult["required"].push_back(fill.onceName);
		}
		addControl(engine,
			{"automation.get", 1,
				"The automation settings. followsEvents (default false): when an audio event or MIDI part moves, the "
				"automation of its track in its range moves with it and replaces the points where it lands. "
				"virginTerritory (default false; reference manual p. 881): automation lanes have no curve before "
				"their first and after their last point, where their parameters have their static values, as between "
				"a terminator point and the next one; without it they have initial values, the first point's before "
				"it and the last point's after it. writeMode (default latch; reference manual pp. 885-887): the "
				"global automation write mode, touch, latch or crossover, how a write pass ends when the control is "
				"released or writing is punched out (see automation.punchOut). trim (default false; p. 888): trim "
				"mode for every track (track.set's trimAutomation is a track's own), in which a write pass on a "
				"volume lane changes the curve of a previous pass instead of "
				"replacing it: the change from that curve where the control is moved raises or lowers the curve from "
				"there on, keeping its shape, up to the punch out (in touch mode returning to it there, otherwise "
				"ending there), and the fill options spread the last change over their sections; where the lane has no "
				"curve, or a gap, a pass in trim mode writes nothing. The pass writes its change as the lane's trim "
				"curve (automationLane.set's trim), kept apart from the curve until it is frozen, see freezeTrim. "
				"fillToPunch, fillToStart, fillToEnd, "
				"fillLoop and fillGaps (default false; pp. 890-891): the fill options, what a punch out writes across "
				"their sections of a lane. fillToPunchOnce, fillToStartOnce, fillToEndOnce, fillLoopOnce and "
				"fillGapsOnce (default false; pp. 891-892): the fill option is one shot, on for the next write pass "
				"only and off, with this flag, once no lane writes any more; without it, it stays on (continuous "
				"fill). suspendRead and suspendWrite (default none; pp. 892-893): the parameter groups whose "
				"automation "
				"doesn't play, or isn't written, on any track or bus, as if each of their lanes had "
				"automationLane.set's flag, and also lanes added later: volume, pan, eq (the equalizer's "
				"parameters), dynamics (the channel strip's modules without the equalizer), sends, inserts (the "
				"plugins in insert slots), mute and others (the pre section, the direct routing switches, "
				"instruments, MIDI effects and MIDI controllers). They are saved with the project. The rest are the "
				"automation panel's Settings page "
				"(reference manual "
				"pp. 893-894), saved with the project: showDataOnTracks (default true), whether audio waveforms or "
				"MIDI "
				"events show on automation tracks; continueOnTransportJump (default false), whether writing automation "
				"goes on when playback locates (transport.locate to a position or target) instead of punching out and "
				"waiting for automation.punchOut, the control's release; revealOnWrite (default false), whether the "
				"automation track of a parameter "
				"written shows as its writing begins; lastTouchedParameter (default off, also atTop or "
				"nextAutomationTrack), how "
				"the last touched parameter shows, see automation.touched; returnTime (default 0, seconds, up to 10), "
				"how fast an automated parameter returns to a previously automated value when the control is "
				"released in touch mode; reductionLevel (default 50, percent 0 to 100), how much punching out reduces "
				"the points a pass wrote, 0 removing those on a straight line between their neighbours, such as "
				"repeated values, and up to 100 those within a thousandth of the parameter's range of it; "
				"spikeDetectionRange (default 0, milliseconds 0 to 200), the period in which a sudden change and back "
				"counts as an unwanted spike, which punching out removes; freezeTrim (default manually, also "
				"onPassEnd or onLeavingTrimMode; pp. 889, 894), when a trim curve freezes into the automation curve: "
				"with automation.freezeTrim, as a write pass in trim mode writes, or when trim is switched off for the "
				"tracks it takes out of trim mode, those without track.set's trimAutomation (automation.set run on its "
				"own, not in a transaction), and for a track when its trimAutomation is switched off while trim is. "
				"writingLanes: the lanes a write pass of which is running now, which with their write flag is the "
				"write status a W button shows (off, enabled, writing); the event automation.writing announces the "
				"list, as writingLanes, whenever it changes. "
				"showDataOnTracks and revealOnWrite act in the project window.",
				objectSchema({}), settingsResult, true},
			[this](CommandContext&) { return automationSettingsJson(); });
		// Only a change of virginTerritory or the Settings page's options changes the project (project.revision): the
		// rest are the user's settings.
		// A transaction can run it, and if the transaction fails, addEdit puts them back.
		CommandInfo setInfo{"automation.set", 1,
			"Changes the automation settings (see automation.get). The user's settings (followsEvents, the write "
			"mode, trim and the fill options) stay when a new project starts, and followsEvents and the write mode "
			"when GNUbase starts again (the user settings editing.automationFollowsEvents and "
			"editing.automationWriteMode); virginTerritory, the Settings page's "
			"options, suspendRead and suspendWrite are saved with the project. What is given changes: suspendRead "
			"and suspendWrite replace their lists, a fill option switched off loses its one-shot flag, and "
			"suspending the writing of a group punches its running write passes out. None of the settings is an undo "
			"step; only such a punch out is one (Punch out automation write). Run on its own, only a change of the "
			"project's or a punch out changes the project (project.revision); in a transaction, the transaction "
			"counts as a change.",
			// What is given changes; the rest stays as it is.
			objectSchema(settingsProperties), settingsResult, false};
		Handler set = [this](Project& project, CommandContext& context)
		{
			const Json& parameters = context.parameters();
			AutomationUserSettings& settings = m_automationSettings;
			settings.followsEvents = parameters.value("followsEvents", settings.followsEvents);
			project.automationSettings = automationSettingsFrom(parameters, project.automationSettings);
			project.virginTerritory = parameters.value("virginTerritory", project.virginTerritory);
			if (parameters.contains("writeMode"))
				settings.writeMode = automationWriteModeFromName(parameters.at("writeMode").get<std::string>());
			settings.trim = parameters.value("trim", settings.trim);
			for (const FillSetting& fill : g_fillSettings)
			{
				settings.*fill.on = parameters.value(fill.name, settings.*fill.on);
				settings.*fill.once = settings.*fill.on && parameters.value(fill.onceName, settings.*fill.once);
			}
			std::vector<ObjectId> suspended;
			for (const auto& [id, pass] : m_automationPasses)
				if (pass.active &&
					project.automationSettings.suspendWrite.count(automationGroup(project.automation.at(id).target)) !=
						0)
					suspended.push_back(id);
			for (const ObjectId id : suspended)
				endPassOfLane(project, context, id);
			Json result = automationSettingsJson();
			context.emit("automation.changed", result);
			return result;
		};
		m_edits[setInfo.name] = {setInfo, set};
		engine.registerCommand(std::move(setInfo),
			[this, &engine, set = std::move(set)](CommandContext& context)
			{
				const bool virginTerritory = m_project.virginTerritory;
				const AutomationUserSettings userSettings = m_automationSettings;
				const bool trim = userSettings.trim;
				const Json before = toJson(m_project.automationSettings);
				const auto writing = [this]
				{
					return std::count_if(m_automationPasses.begin(), m_automationPasses.end(),
						[](const auto& each) { return each.second.active; });
				};
				const auto running = writing();
				std::optional<Project> old; // Suspend Write punches running passes out: an undo step, as punchOut's
				if (running != 0)
					old = m_project;
				Json result = set(m_project, context);
				keepAutomationUserSettings(engine, context, userSettings);
				const bool punchedOut = old.has_value() && writing() != running;
				if (punchedOut)
					record("Punch out automation write", *old, std::nullopt, context);
				const bool changed = punchedOut || m_project.virginTerritory != virginTerritory ||
					toJson(m_project.automationSettings) != before;
				if (changed)
					publish();
				announceWriting(context);
				if (changed)
					announceAutomationValues(context); // virgin territory leaves gaps, Suspend Read whole lanes out
				// Freeze Trim On Leaving Trim Mode (reference manual p. 894): trim switched off freezes the trim
				// curves of the tracks that leave trim mode, those without one of their own, an undo step of its own.
				Json leaving = Json::array();
				for (const auto& [id, lane] : m_project.automation)
					if (!lane.trim.empty() && lane.bus == 0 && !m_project.trackById.at(lane.track).trimAutomation)
						leaving.push_back(lane.track);
				if (trim && !m_automationSettings.trim &&
					m_project.automationSettings.freezeTrim == "onLeavingTrimMode" && !leaving.empty())
					context.call("automation.freezeTrim", {{"tracks", leaving}});
				return result;
			});

		// The last touched parameters (the automation panel's Last Touched Parameter, reference manual p. 894).
		const Json touchedItem = objectSchema(
			{{"track", idSchema}, {"channel", idSchema}, {"target", target}}, {"track", "channel", "target"});
		addControl(engine,
			{"automation.touched", 1,
				"The parameters the last parameter.set and channel.set calls set, most recent first, at most 16: "
				"each with its track, channel and target, as parameter.list names the target. The automation panel's "
				"Last Touched Parameter setting (automation.set) says how the last one shows; the parameter selector "
				"lists them at the top (reference manual p. 880). A new or loaded project starts with none. "
				"parameter.set and channel.set announce the list in the event automation.touched, once per call that "
				"touched a parameter; it also has held false when parameter.set got that, as from a MIDI remote "
				"control.",
				objectSchema({}), objectSchema({{"touched", arraySchema(touchedItem)}}, {"touched"}), true},
			[this](CommandContext&) { return touchedParametersJson(); });
		add(engine,
			{"automation.punchOut", 1,
				"Punches a running write pass out: the lane (lane), every lane of a track (track) or of a bus (bus), "
				"or every lane of the project (none given), ended at the project cursor per the write mode and the "
				"fill options "
				"(automation.set): in touch mode the parameter returns to the previously set value, in latch and "
				"crossover mode the last value is kept, and with virgin territory a pass that ends inside a gap ends "
				"with a terminator point (reference manual pp. 885-887, 881). Cancels a waiting fader write on the "
				"lane. This is the control released in touch "
				"mode, or Write clicked while automation is written (p. 885); it also lets a lane write again that a "
				"locate or the cycle punched out while its control was held, as the released of channel.set and "
				"parameter.set does on the mouse button up. Passes also punch out when playback "
				"stops, rewinds or forwards (transport.locate by seconds), locates elsewhere unless "
				"continueOnTransportJump is on, or reaches the right locator in cycle mode. One undo step. Returns the "
				"lanes that were punched out.",
				objectSchema({{"lane", idSchema}, {"track", idSchema}, {"bus", idSchema}}),
				{{"type", "object"}, {"properties", {{"lanes", {{"type", "array"}}}}}, {"required", {"lanes"}}}, false},
			[this](Project& project, CommandContext& context)
			{
				const Json& parameters = context.parameters();
				const Json transport = context.call("transport.get");
				Json lanes = Json::array();
				if (parameters.contains("lane"))
				{
					const ObjectId id = parameters.at("lane").get<ObjectId>();
					find(project.automation, id, "automation lane");
					lanes.push_back(id);
				}
				else if (parameters.contains("track"))
				{
					const ObjectId track = parameters.at("track").get<ObjectId>();
					find(project.trackById, track, "track");
					for (const auto& [id, lane] : project.automation)
						if (lane.track == track)
							lanes.push_back(id);
				}
				else if (parameters.contains("bus"))
				{
					const ObjectId bus = parameters.at("bus").get<ObjectId>();
					require(busOrNull(project, bus) != nullptr, "no bus " + idText(bus));
					for (const auto& [id, lane] : project.automation)
						if (lane.bus == bus)
							lanes.push_back(id);
				}
				else
				{
					for (const auto& [id, lane] : project.automation)
						lanes.push_back(id);
				}
				for (const Json& id : lanes)
					endPassOfLane(project, context, id.get<ObjectId>());
				return Json{{"lanes", std::move(lanes)}};
			});
		const Json idList = arraySchema(idSchema);
		add(engine,
			{"automation.switchAll", 1,
				"Switches the reading (read) or writing (write) of automation on or off for every track and bus, as "
				"Activate/Deactivate Read and Write for All Tracks do (reference manual pp. 871, 885). read sets every "
				"automation lane's read. write sets the Write Automation of every track with a channel and of every "
				"bus (track.set's and bus.set's writeAutomation): on, it turns the reading of every lane on too, "
				"unless read says otherwise; off, it also turns the lanes' own write off and punches the running "
				"write passes out and releases the lanes that a jump of playback blocked. Give at least one of them, "
				"or toggle alone: with read it turns the reading off while any lane reads, else on; with write the "
				"writing off while any track, bus or lane has write on, else on, but while a write pass runs it only "
				"punches the running passes out and releases the blocked lanes. One undo step, and none if everything "
				"is as asked already. "
				"Returns the lanes, tracks and busses that changed.",
				needsOne(objectSchema({{"read", booleanSchema}, {"write", booleanSchema},
					{"toggle", {{"type", "string"}, {"enum", {"read", "write"}}}}})),
				objectSchema(
					{{"lanes", idList}, {"tracks", idList}, {"busses", idList}}, {"lanes", "tracks", "busses"}),
				false},
			[this](Project& project, CommandContext& context) { return switchAllAutomation(project, context); });
		add(engine,
			{"automation.freezeTrim", 1,
				"Freezes trim curves (reference manual p. 889): the points of a lane that keeps a trim curve apart "
				"(automationLane.set) become its curve with the trim curve's values added, and the lane keeps no trim "
				"curve any more. The lane (lane: Freeze Trim of a parameter), the lanes of tracks (tracks: Freeze Trim "
				"Automation of Selected Tracks), or every lane of the project (neither given: Freeze All Trim "
				"Automation in Project). A write pass running on such a lane punches out first. With automation.set's "
				"freezeTrim onLeavingTrimMode, switching trim off runs it for the tracks that leave trim mode; with "
				"onPassEnd, a write "
				"pass in trim mode freezes its trim as it writes. One undo step. Returns the lanes it froze.",
				objectSchema({{"lane", idSchema}, {"tracks", arraySchema(idSchema)}}),
				{{"type", "object"}, {"properties", {{"lanes", {{"type", "array"}}}}}, {"required", {"lanes"}}}, false},
			[this](Project& project, CommandContext& context)
			{
				const Json& parameters = context.parameters();
				std::set<ObjectId> tracks;
				for (const Json& track : parameters.value("tracks", Json::array()))
					tracks.insert(find(project.trackById, track.get<ObjectId>(), "track").id);
				if (parameters.contains("lane"))
					find(project.automation, parameters.at("lane").get<ObjectId>(), "automation lane");
				Json frozen = freezeTrims(project, context,
					[&](const AutomationLane& lane)
					{
						return (!parameters.contains("lane") || parameters.at("lane") == lane.id) &&
							(!parameters.contains("tracks") || tracks.count(lane.track) != 0);
					});
				if (frozen.empty())
					context.markUnchanged(); // nothing to freeze: no modified project without an undo step
				return Json{{"lanes", std::move(frozen)}};
			});
		const Json pluginParameter = objectSchema(
			{{"id", {{"type", "integer"}}}, {"name", {{"type", "string"}}}, {"module", {{"type", "string"}}},
				{"unit", {{"type", "string"}}}, {"minimum", numberSchema}, {"maximum", numberSchema},
				{"default", numberSchema}, {"stepCount", {{"type", "integer"}}}, {"stepped", booleanSchema},
				{"automatable", booleanSchema}, {"hidden", booleanSchema}, {"readOnly", booleanSchema},
				{"file", booleanSchema}, {"value", numberSchema}, {"interpolated", {{"type", "boolean"}}},
				{"changed", {{"type", "boolean"}}}, {"set", {{"type", {"number", "null"}}}}},
			{"id", "value"});
		const Json slotParameters = objectSchema(
			{{"slot", idSchema}, {"generation", {{"type", "integer"}, {"minimum", 0}}},
				{"parameters", arraySchema(pluginParameter)}, {"rescan", {{"type", "boolean"}}},
				{"noteNames",
					arraySchema(objectSchema(
						{{"key", {{"type", "integer"}}}, {"name", {{"type", "string"}}}}, {"key", "name"}))},
				{"noteExpressions", arraySchema(noteExpressionSchema())}},
			{"slot", "parameters"});
		addEdit(engine,
			{"plugin.parameters", 1,
				"What the plugins of the slots reported of their parameters and their values when the engine made "
				"them or re-read them after a rescan (docs/plugin-api.md, \"Parameters and automation\"), so that "
				"parameter.list, automation lanes and their texts reach plugins that aren't built in. The engine posts "
				"it when a plugin gets ready or asks for a rescan, or when the keys an instrument names or the note "
				"expressions it lists changed. Its noteExpressions are the instrument's own, with their names and "
				"ranges (#1516), read when its note names are read. It is "
				"not part of the project file or of undo. Each "
				"slot's list updates the metadata. A re-posted list keeps a parameter's value, which the plugin's own "
				"reports update; a list with rescan true takes the plugin's freshly read values as its own, as its own "
				"changes do, and doesn't send them back to the plugin, but for parameters that a modulator or "
				"automation moves, which keep theirs, unless the rescan marks them changed: their read value differs "
				"from the one the plugin "
				"was last given, so they are the plugin's own change, such as a preset it loaded and told only by "
				"asking for a rescan. set is the value that was set for the slot when the plugin's was read, null for "
				"none: a value set since then stays. A parameter's interpolated says whether the "
				"plugin interpolates linearly between changes (VST3), so automation sends it breakpoints. A slot that "
				"is gone is skipped, and so is a list whose generation isn't the slot's plugin instance's now, such "
				"as a rescan that was on its way when undo put the slot's earlier state back. A hosted instrument's "
				"slot has its channel's id (#73); its noteNames are the keys the instrument names, such as a drum "
				"kit's "
				"pads, which the drum editor takes as the instrument's sounds (reference manual p. 1234).",
				objectSchema({{"slots", arraySchema(slotParameters)}}, {"slots"}), {{"type", "object"}}, false},
			"Plugin parameters",
			[this](Project& project, CommandContext& context)
			{
				context.markUnrecorded();
				const auto sameMetadata = [](const PluginParameter& a, const PluginParameter& b)
				{
					return a.id == b.id && a.name == b.name && a.module == b.module && a.unit == b.unit &&
						a.minimum == b.minimum && a.maximum == b.maximum && a.defaultValue == b.defaultValue &&
						a.stepCount == b.stepCount && a.stepped == b.stepped && a.automatable == b.automatable &&
						a.hidden == b.hidden && a.readOnly == b.readOnly && a.file == b.file &&
						a.interpolates == b.interpolates;
				};
				bool changed = false;
				const std::set<std::pair<ObjectId, uint32_t>> moved = movedParameters(project, true);
				for (const Json& slot : context.parameters().at("slots"))
				{
					const ObjectId id = slot.at("slot").get<ObjectId>();
					const bool instrumentSlot = project.slots.count(id) == 0;
					const Channel* hosted = instrumentSlot ? hostedInstrumentChannel(project, id) : nullptr;
					if (instrumentSlot && hosted == nullptr)
						continue; // the slot went before the posted list ran
					if (const auto generation = slot.find("generation"); generation != slot.end() &&
						m_slotPresets.generation && m_slotPresets.generation(id) != generation->get<uint64_t>())
						continue; // the slot's plugin instance was made again since, e.g. by undo
					if (const auto names = slot.find("noteNames"); instrumentSlot && names != slot.end())
					{
						InstrumentNoteNames read{hosted->instrument, {}};
						// ponytail: a key's first name, whatever port and channel; per channel if a kit ever needs it.
						for (const Json& each : *names)
							if (const int key = each.at("key").get<int>(); key >= 0 && key <= 127)
								read.names.emplace(key, each.at("name").get<std::string>());
						const auto old = project.instrumentNoteNames.find(id);
						if (old == project.instrumentNoteNames.end()
								? !read.names.empty()
								: old->second.names != read.names || old->second.plugin != read.plugin)
						{
							project.instrumentNoteNames[id] = std::move(read);
							++project.noteNamesRevision;
							changed = true;
						}
					}
					if (const auto expressions = slot.find("noteExpressions");
						instrumentSlot && expressions != slot.end())
					{
						InstrumentNoteExpressions read{hosted->instrument, {}};
						for (const Json& each : *expressions)
							read.expressions.push_back(noteExpressionFromJson(each));
						const auto old = project.instrumentNoteExpressions.find(id);
						const auto same = [](const std::vector<plugin::NoteExpressionInfo>& a,
											  const std::vector<plugin::NoteExpressionInfo>& b)
						{ return std::equal(a.begin(), a.end(), b.begin(), b.end(), sameNoteExpression); };
						if (old == project.instrumentNoteExpressions.end()
								? !read.expressions.empty()
								: old->second.plugin != read.plugin || !same(old->second.expressions, read.expressions))
						{
							project.instrumentNoteExpressions[id] = std::move(read);
							++project.noteExpressionsRevision;
							changed = true;
						}
					}
					const std::map<uint32_t, double>& setValues =
						instrumentSlot ? hosted->instrumentParameters : project.slots.at(id).parameters;
					const bool rescan = slot.value("rescan", false);
					std::vector<PluginParameter> parameters;
					std::vector<bool> changedValues;
					std::vector<bool> outdated; // a value was set for the slot since the plugin's was read
					const bool builtin = processors::findBuiltinPlugin(
											 instrumentSlot ? hosted->instrument : project.slots.at(id).plugin) !=
						nullptr; // gets the values set with its automation, so a rescan doesn't know them
					for (const Json& each : slot.at("parameters"))
					{
						PluginParameter parameter;
						changedValues.push_back(each.value("changed", false));
						parameter.id = each.at("id").get<uint32_t>();
						const auto setNow = setValues.find(parameter.id);
						const auto setThen = each.find("set");
						outdated.push_back(!builtin && setThen != each.end() && setNow != setValues.end() &&
							(setThen->is_null() || setThen->get<double>() != setNow->second));
						parameter.name = each.at("name").get<std::string>();
						parameter.module = each.at("module").get<std::string>();
						parameter.unit = each.at("unit").get<std::string>();
						parameter.minimum = each.at("minimum").get<double>();
						parameter.maximum = each.at("maximum").get<double>();
						parameter.defaultValue = each.at("default").get<double>();
						parameter.stepCount = each.at("stepCount").get<uint32_t>();
						parameter.stepped = each.at("stepped").get<bool>();
						parameter.automatable = each.at("automatable").get<bool>();
						parameter.hidden = each.at("hidden").get<bool>();
						parameter.readOnly = each.at("readOnly").get<bool>();
						parameter.file = each.value("file", false);
						parameter.value = each.at("value").get<double>();
						parameter.interpolates = each.value("interpolated", false);
						// A value the host set for the slot is the one to play and send, not the plugin's state value.
						parameter.fromPlugin = setValues.count(parameter.id) == 0;
						const std::string name = "plugin parameter " + std::to_string(parameter.id);
						require(std::isfinite(parameter.minimum) && std::isfinite(parameter.maximum) &&
								std::isfinite(parameter.defaultValue) && std::isfinite(parameter.value),
							name + " must have finite numbers");
						require(
							parameter.minimum <= parameter.maximum, name + " must have a minimum at most its maximum");
						parameters.push_back(std::move(parameter));
					}
					const auto old = project.pluginParameters.find(id);
					std::vector<PluginParameter>& stored = project.pluginParameters[id];
					for (size_t i = 0; i < parameters.size(); ++i)
					{
						PluginParameter& parameter = parameters[i];
						// The values are fresh from the plugin and follow it, as its own changes do; they aren't sent
						// back to it. But one that automation or modulation moves is where the signal moved it, unless
						// the plugin changed it itself, which the rescan's changed says. Nor do they replace a value
						// set after the plugin's was read, such as by an undo, which the plugin gets later.
						const bool fresh =
							rescan && !outdated[i] && (moved.count({id, parameter.id}) == 0 || changedValues[i]);
						parameter.fromPlugin = parameter.fromPlugin || fresh;
						if (fresh || old == project.pluginParameters.end())
							continue;
						for (const PluginParameter& before : old->second)
							if (before.id == parameter.id)
							{
								// A re-posted list has the values the plugin had when it was made or loaded a state;
								// the document's follow the plugin's reports and must not go back.
								parameter.value = before.value;
								parameter.fromPlugin = before.fromPlugin;
							}
					}
					const bool metadataChanged = old == project.pluginParameters.end() ||
						old->second.size() != parameters.size() ||
						!std::equal(parameters.begin(), parameters.end(), old->second.begin(), sameMetadata);
					if (instrumentSlot && metadataChanged)
						context.emit("instrument.parametersChanged", {{"channel", id}, {"metadata", true}});
					if (!metadataChanged)
					{
						Json values = Json::array();
						for (size_t i = 0; i < parameters.size(); ++i)
						{
							const PluginParameter& before = old->second[i];
							const PluginParameter& now = parameters[i];
							if (before.value == now.value && before.fromPlugin == now.fromPlugin)
								continue;
							changed = true;
							if (instrumentSlot)
								values.push_back({{"parameter", now.id}, {"value", now.value}});
						}
						if (!values.empty())
							context.emit("instrument.parametersChanged",
								{{"channel", id}, {"metadata", false}, {"values", std::move(values)}});
					}
					changed = changed || metadataChanged;
					stored = std::move(parameters);
				}
				if (resolvePendingDefaultQuickControls(project, context))
					changed = true;
				if (!changed)
					context.markUnchanged();
				return Json::object();
			});
		const Json pluginChange = objectSchema(
			{{"kind", enumSchema({"value", "begin", "end"})}, {"value", numberSchema},
				{"position", {{"type", "integer"}}}, {"playing", booleanSchema}, {"lap", {{"type", "integer"}}},
				{"arrangerJumps", {{"type", "integer"}}}, {"locates", {{"type", "integer"}}},
				{"lapFrom", {{"type", "integer"}}}, {"arrangerJumpFrom", {{"type", "integer"}}},
				{"gesture", {{"type", "integer"}}}, {"record", booleanSchema}},
			{"kind", "value", "position"});
		addEdit(
			engine,
			{"automation.pluginChanges", 1,
				"The changes a plugin in a slot made itself in its editor, between ParamGestureBegin and "
				"ParamGestureEnd, with the project position in samples of each, the cycle lap, arranger turns and "
				"locates playback had at its frame, and whether it played. The engine posts it; a change on a "
				"write-enabled lane is written as its write pass's point there, sample-accurately, judged by that "
				"stamp and not by a later transport state, and a gesture's end releases the lane (touch automation, "
				"reference manual pp. 870-872). A change whose locates is older than the transport's now was queued "
				"before a locate and is dropped rather than open a pass at its old position; a gesture's end is still "
				"applied, releasing the lane as of now (#2541). A change the plugin marked DontRecord (record false, "
				"e.g. a mapped controller or a value its processor reported) updates the document's value without "
				"writing automation. A change to a parameter the document doesn't list, such as a read-only meter or a "
				"hidden one, is skipped and the result says so. The document's values of the slot's parameters follow "
				"the plugin's. A hosted instrument's slot has its channel's id (#73); its changes are written on the "
				"lanes of its track's instrument parameters. more has the changes of further parameters of the slot: "
				"while the engine is busy, the plugin's changes wait and go in one command (#3172), which is skipped "
				"only if none of its parameters can be automated.",
				objectSchema(
					{{"slot", idSchema}, {"parameter", {{"type", "integer"}}}, {"changes", arraySchema(pluginChange)},
						{"more",
							arraySchema(objectSchema(
								{{"parameter", {{"type", "integer"}}}, {"changes", arraySchema(pluginChange)}},
								{"parameter", "changes"}))},
						{"merge", {{"type", "string"}}}},
					{"slot", "parameter", "changes"}),
				{{"type", "object"}}, false},
			"Write automation",
			[this](Project& project, CommandContext& context)
			{
				const std::optional<bool> outcome =
					applyPluginChanges(project, context, context.parameters(), context.call("transport.get"));
				if (!outcome)
					return Json{{"skipped", true}}; // the slot went, or the parameter isn't one to automate
				return Json::object();
			},
			[](const Json& parameters) { return parameters.value("merge", std::string()); });

		// MIDI controller input written while a track records and writes automation (#2502, reference manual p. 1184):
		// the audio thread queued it, and this writes it onto the controllers' automation tracks.
		add(engine,
			{"automation.writeInput", 1,
				"Writes the MIDI controller input that record-enabled MIDI and instrument tracks that write automation "
				"received since the last call onto the controllers' automation tracks, at the positions playback "
				"played "
				"it (CC Automation Setup's Record Destination on conflict, reference manual pp. 1183-1185). The audio "
				"thread queues it while the transport records, and the engine posts this command when it does; clients "
				"need not call it. Controllers whose destination is the MIDI part are recorded there instead, and "
				"controller input queued before a locate is dropped if it reaches the writer after it. One undo step "
				"per call, and none when the queue was empty.",
				objectSchema({}), noResult, false},
			[this](Project& project, CommandContext& context)
			{
				if (!writeControllerAutomation(project, context))
					context.markUnchanged(); // nothing written: no modified project without an undo step
				return Json::object();
			});

		// A write pass that the cycle's lap or an arranger turn ended is punched out when the audio thread plays it,
		// not only at the lane's next write (#2461).
		add(engine,
			{"automation.syncLaps", 1,
				"Punches out the write passes that playback's cycle lap (the right locator reached in cycle mode, "
				"reference manual p. 885) or an arranger turn (p. 894) ended since their last write, where playback "
				"was, and blocks the lane of one whose control is still held until it is released, as the lane's next "
				"write would. Until then automation.get's writingLanes, the event automation.writing and the W buttons "
				"showed the lane as writing. The engine posts this command itself when the audio thread played a lap "
				"or turn, or when a delayed fader is waiting to start a new pass. One undo step when a pass ends or "
				"a delayed write starts, and none otherwise.",
				objectSchema({}), noResult, false},
			[this](Project& project, CommandContext& context)
			{
				// What the lane's queued writes carry comes first, so that the take keeps them (#70).
				const Json transport = context.call("transport.get");
				bool wrote = writeControllerAutomation(project, context, transport);
				wrote = flushPluginChanges(project, context, transport) || wrote;
				wrote = endLappedPasses(project, context, transport) || wrote;
				wrote = resumeFaderWrites(project, context, transport) || wrote;
				if (!wrote)
				{
					context.markUnchanged(); // nothing ended: no modified project without an undo step
					context.leaveOutOfLog(); // the engine's own run that changed nothing
				}
				return Json::object();
			});

		// The CC Automation Setup dialog (reference manual pp. 1184-1185). Its settings are saved with the project, not
		// part of undo; playback combines a controller's part and automation lane data by its merge mode (#2542).
		const Json ccDestination = enumSchema({"midiPart", "automationTrack"});
		const Json ccControllerItem = objectSchema(
			{{"controller", {{"type", "integer"}, {"minimum", 0}, {"maximum", 127}}},
				{"recordDestination", ccDestination}, {"mergeMode", enumSchema(ccControllerMergeModeNames())}},
			{"controller"});
		const Json ccProperties = {{"recordDestinationOnConflict", ccDestination},
			{"globalMergeMode", enumSchema(ccGlobalMergeModeNames())},
			{"controllers", {{"type", "array"}, {"items", ccControllerItem}, {"uniqueBy", "controller"}}}};
		const Json ccResult = objectSchema( //
			{{"recordDestinationOnConflict", {{"type", "string"}}}, {"globalMergeMode", {{"type", "string"}}},
				{"controllers",
					arraySchema(objectSchema(
						{{"controller", {{"type", "integer"}}}, {"recordDestination", {{"type", "string"}}},
							{"mergeMode", {{"type", "string"}}}},
						{"controller", "recordDestination", "mergeMode"}))}},
			{"recordDestinationOnConflict", "globalMergeMode", "controllers"});
		addControl(engine,
			{"ccAutomation.get", 1,
				"The CC Automation Setup dialog's settings (reference manual pp. 1183-1185), saved with the project: "
				"recordDestinationOnConflict (midiPart, the default, or automationTrack) is where MIDI controller data "
				"goes that a track receives while it records and writes automation; globalMergeMode is how a "
				"controller's part and automation track data combine on playback (replace1PartRange, the default, "
				"replace2LastValueContinues, average or modulation); controllers lists the individual controller "
				"settings, each with its controller number (0-127), recordDestination and mergeMode (useGlobalSettings "
				"or one of the global modes). On playback, a MIDI track that has both part data and an automation lane "
				"for a controller combines them into the lane's curve by that controller's mode: Replace 1 plays the "
				"part inside its part ranges and the lane outside, Replace 2 starts at the part's first controller "
				"event in the range and keeps its last value after the part until the lane's next event, Average "
				"averages the two values, and Modulation scales the part's value by twice the lane's value, clamped "
				"to 0 to 1, with breaks where the scaled lane crosses the clamp. A queued part or input write from "
				"before a locate that reaches the automation writer after it is dropped rather than open a pass at "
				"its old position; a gesture's end still releases the lane as of now.",
				objectSchema({}), ccResult, true},
			[this](CommandContext&) { return toJson(m_project.ccAutomation); });
		CommandInfo ccSetInfo{"ccAutomation.set", 1,
			"Changes the CC Automation Setup settings (see ccAutomation.get): what is given changes, the rest stays. A "
			"controllers array replaces the individual controller settings; each item with its controller number, "
			"recordDestination (default midiPart) and mergeMode (default useGlobalSettings), each controller listed "
			"only once. The settings are saved with the project, not part of undo; a change emits ccAutomation.changed "
			"with the settings.",
			objectSchema(ccProperties), ccResult, false};
		engine.registerCommand(std::move(ccSetInfo),
			[this](CommandContext& context)
			{
				CcAutomationSettings next = ccAutomationSettingsFrom(context.parameters(), m_project.ccAutomation);
				Json result = toJson(next);
				if (result != toJson(m_project.ccAutomation))
				{
					m_project.ccAutomation = std::move(next);
					publish();
					announceAutomationValues(context); // the merge modes shape the controllers' curves
					context.emit("ccAutomation.changed", result);
				}
				return result;
			});
		addControl(engine,
			{"ccAutomation.saveDefault", 1,
				"Saves the project's current CC Automation Setup settings as the defaults that new empty projects "
				"get (the user setting editing.defaultCcAutomation). Not part of undo; the project stays as it is. "
				"Returns the saved settings.",
				objectSchema({}), ccResult, false},
			[this](CommandContext& context)
			{
				const Json saved = toJson(m_project.ccAutomation);
				context.call("settings.set", {{"key", "editing.defaultCcAutomation"}, {"value", saved}});
				return saved;
			});
		addControl(engine,
			{"ccAutomation.loadDefault", 1,
				"Gives the project the default CC Automation Setup settings (the user setting "
				"editing.defaultCcAutomation, or the factory settings while none was saved). Not part of undo; a "
				"change emits ccAutomation.changed with the settings. Returns the project's settings.",
				objectSchema({}), ccResult, false},
			[this](CommandContext& context)
			{
				const Json value = context.call("settings.get", {{"key", "editing.defaultCcAutomation"}}).at("value");
				CcAutomationSettings next = ccAutomationSettingsFrom(value);
				Json result = toJson(next);
				if (result != toJson(m_project.ccAutomation))
				{
					m_project.ccAutomation = std::move(next);
					publish();
					announceAutomationValues(context); // the merge modes shape the controllers' curves
					context.emit("ccAutomation.changed", result);
				}
				return result;
			});
	}

	std::string ProjectModel::backupName() const
	{
		return safeFileName(m_file.empty() ? m_project.name : projectFileStem(std::filesystem::u8path(m_file)));
	}

	void ProjectModel::touchParameter(const Project& project, CommandContext& context)
	{
		const Json& parameters = context.parameters();
		recordTouchedParameter(project, parameters.at("channel").get<ObjectId>(), parameters.at("target"));
		Json touched = touchedParametersJson();
		if (!parameters.value("held", true))
			touched["held"] = false; // a MIDI remote control's, which the mapping assistant's function learn leaves
		context.emit("automation.touched", std::move(touched));
	}

	void ProjectModel::touchParameter(
		const Project& project, ObjectId channel, const Json& target, CommandContext& context)
	{
		recordTouchedParameter(project, channel, target);
		context.emit("automation.touched", touchedParametersJson());
	}

	void ProjectModel::recordTouchedParameter(const Project& project, ObjectId channel, const Json& target)
	{
		Json entry = {{"channel", channel}, {"target", target}, {"track", ObjectId{0}}};
		const auto found = project.channels.find(channel);
		if (found != project.channels.end())
			entry["track"] = found->second.track;
		m_touchedParameters.erase(
			std::remove_if(m_touchedParameters.begin(), m_touchedParameters.end(), [&entry](const Json& each)
				{ return each.at("channel") == entry.at("channel") && each.at("target") == entry.at("target"); }),
			m_touchedParameters.end());
		m_touchedParameters.insert(m_touchedParameters.begin(), std::move(entry));
		if (m_touchedParameters.size() > g_maxTouchedParameters)
			m_touchedParameters.pop_back();
	}

	void ProjectModel::registerMediaFolderCommands(Engine& engine, Jobs& jobs)
	{
		const Json stringSchema = {{"type", "string"}};
		const Json nullableString = {{"type", {"string", "null"}}};
		const Json booleanSchema = {{"type", "boolean"}};
		const Json numberSchema = {{"type", "number"}};

		add(engine,
			{"project.location", 1,
				"Where the project is: its project file (set by project.save and project.load), or null for a project "
				"that has none yet; its project folder, that of the file or for a project without one the folder that "
				"project.new made it in, and the media folder in it, where recordings, imports, media.add with copy "
				"and media.prepareArchive put audio files, both null without one; and name, which project.backup names "
				"the backup by "
				"default: the project file's name without the .dawproject extension, or else the project's name, "
				"either made a name that files can have on every platform; and autoSaveOf, for a project opened from "
				"an auto save (see project.autoSave) of a project file, that file, next to the folder Auto Saves and "
				"named as the auto save without its number, which may be gone: null otherwise, also for an auto save "
				"of an untitled project. Save proposes it. warnings are those of the project.load, or of the template "
				"of project.new, that opened the project, until it is saved.",
				objectSchema(Json::object()),
				objectSchema({{"file", nullableString}, {"folder", nullableString}, {"mediaFolder", nullableString},
								 {"name", stringSchema}, {"autoSaveOf", nullableString},
								 {"warnings", {{"type", "array"}, {"items", stringSchema}}}},
					{"file", "folder", "mediaFolder", "name", "autoSaveOf", "warnings"}),
				true},
			[this](Project&, CommandContext&)
			{
				const auto orNull = [](const std::string& path) { return path.empty() ? Json() : Json(path); };
				return Json{{"file", orNull(m_file)}, {"folder", orNull(projectFolder().u8string())},
					{"mediaFolder", orNull(mediaFolder().u8string())}, {"name", backupName()},
					{"autoSaveOf", orNull(m_autoSaveOf)}, {"warnings", m_loadWarnings}};
			});

		const Json integerSchema = {{"type", "integer"}};
		const Json copied = objectSchema({{"media", integerSchema}, {"from", stringSchema}, {"to", stringSchema}});
		const Json missing = objectSchema({{"media", integerSchema}, {"path", stringSchema}});
		addControl(engine,
			{"media.prepareArchive", 1,
				"Makes the project self-contained, so that its folder can be archived or moved: copies media files, "
				"freeze files and track pictures from outside its folder into Audio, Freeze and Track Pictures "
				"respectively, each once per path and kind. Copies run as a job: this returns at once, job.progress "
				"and job.finished follow, and job.cancel stops it and removes the copies. Once done, media and "
				"tracks point at the copies as one undo step (media.relink, track.relinkFreeze, "
				"track.relinkPicture). The job lists copied ({media or tracks, from, to}) and missing ({media or "
				"tracks, path}), with picture: true on picture entries. Unreadable files keep their paths. Media and "
				"tracks whose paths changed meanwhile keep their new paths and are listed as changed and "
				"changedTracks (unique track ids). The project must have a project folder; save it again without "
				"embedding "
				"to keep the new paths. media limits copying to those media files, without freeze files or pictures, "
				"such as the ones track.import added (Copy to Active Project Folder, reference manual p. 205).",
				objectSchema({{"media", {{"type", "array"}, {"items", integerSchema}}}}),
				objectSchema({{"job", Jobs::schema()}}, {"job"}), false},
			[this, &jobs](CommandContext& context)
			{
				const std::filesystem::path folder = projectFolder();
				require(!folder.empty(), "save the project first: media are copied into its project folder");
				const Json& parameters = context.parameters();
				for (const Json& id : parameters.value("media", Json::array()))
					require(m_project.media.count(id.get<ObjectId>()) != 0, "no media file " + id.dump());
				const auto chosen = [&parameters](ObjectId id)
				{
					if (!parameters.contains("media"))
						return true;
					const Json& media = parameters.at("media");
					return std::find(media.begin(), media.end(), Json(id)) != media.end();
				};
				std::vector<MediaCopy> files;
				for (const auto& [id, media] : m_project.media)
					if (chosen(id) && !isInside(media.path, folder))
						files.push_back({id, media.path, {}, {}});
				if (!parameters.contains("media"))
				{
					addFreezeCopies(m_project, folder, false, files);
					addPictureCopies(m_project, folder, false, files);
				}
				return Json{{"job",
					startMediaCopy(jobs, "media.prepareArchive", std::move(files), mediaFolder(), "Prepare archive",
						m_openedRevision)}};
			});
		const Json pictureEntry = objectSchema(
			{{"track", integerSchema}, {"from", stringSchema}, {"path", stringSchema}}, {"track", "from", "path"});
		const Json trackIds = {{"type", "array"}, {"items", integerSchema}};
		addEdit(engine,
			{"track.relinkPicture", 1,
				"Points tracks at picture copies as one undo step. An entry applies only if its track still has "
				"the picture from and path is a readable regular file; otherwise it is skipped. Paths are kept "
				"absolute, as in track.set. With project, every entry is skipped unless that project is still open "
				"(project.revision's project). Returns the tracks relinked and skipped; emits track.changed.",
				objectSchema(
					{{"files", {{"type", "array"}, {"items", pictureEntry}}}, {"project", integerSchema}}, {"files"}),
				objectSchema({{"relinked", trackIds}, {"skipped", trackIds}}, {"relinked", "skipped"}), false},
			"Relink track pictures",
			[this](Project& project, CommandContext& context)
			{
				const Json& parameters = context.parameters();
				const bool otherProject =
					parameters.contains("project") && parameters.at("project").get<uint64_t>() != m_openedRevision;
				Json relinked = Json::array();
				Json skipped = Json::array();
				for (const Json& entry : parameters.at("files"))
				{
					const auto id = entry.at("track").get<ObjectId>();
					const std::string path = entry.at("path").get<std::string>();
					require(!path.empty(), "path must not be empty");
					const auto track = project.trackById.find(id);
					std::error_code error;
					const auto absolute = std::filesystem::absolute(std::filesystem::u8path(path), error);
					if (otherProject || track == project.trackById.end() ||
						track->second.picture != entry.at("from").get<std::string>() || error ||
						!std::filesystem::is_regular_file(absolute, error) ||
						!detail::openFile(absolute.u8string(), "rb"))
					{
						skipped.push_back(id);
						continue;
					}
					track->second.picture = absolute.lexically_normal().u8string();
					context.emit("track.changed", {{"track", toJson(track->second)}});
					relinked.push_back(id);
				}
				return Json{{"relinked", std::move(relinked)}, {"skipped", std::move(skipped)}};
			});

		addControl(engine,
			{"project.revision", 1,
				"A number that grows with every change of the project: every edit, undo and redo, and loading or "
				"starting a project. quantize.savePreset, quantize.renamePreset, quantize.removePreset and "
				"quantize.extractGroove also advance it when they change the quantize preset saved with the project, "
				"without an undo step, and so does the drum editor's Solo Instrument (editor.set soloInstrument) when "
				"the selected notes it solos change: it goes on or off with notes selected, or the selection changes "
				"while it is on, even if what plays stays the same. Neither changes the project: modified stays as "
				"it was. project.load with revision loads only if it hasn't changed. modified says "
				"whether the project changed since it was last saved, loaded or started; undoing back to the saved "
				"state still counts as a change, and so does a hosted plugin that says its state changed, which "
				"doesn't advance the revision. project identifies the open project: the revision at which it was "
				"loaded or started, so it changes only when another project is opened. project.titleChanged "
				"announces a change of modified, with the project's name (see project.location).",
				objectSchema(Json::object()),
				objectSchema({{"revision", integerSchema}, {"modified", booleanSchema}, {"project", integerSchema}},
					{"revision", "modified", "project"}),
				true},
			[this](CommandContext&)
			{
				return Json{{"revision", m_revision}, {"modified", m_revision != m_savedRevision},
					{"project", m_openedRevision}};
			});

		engine.registerCommand(
			{"project.backup", 1,
				"Backs the project up as it is now into folder, which must be empty or new: the project file, named "
				"name (by default after the project file, or else the project), and copies of its media in the "
				"folder Audio, of its frozen tracks' freeze files in Freeze, and of track pictures in Track Pictures, "
				"each once per path and kind. The project file "
				"refers to these copies relative to itself, so that the folder opens on another machine. The files in "
				"the Mixdown "
				"folder of the project's folder, where File > Export > "
				"Audio Mixdown puts mixdowns, go along into the folder Mixdown, unless skipMixdown is true. The "
				"project itself stays as it is. minimize keeps only the ranges of audio files "
				"that audio events play, with handles seconds (default 1) before and after, but files that a sampler "
				"track plays go along whole; removeUnused leaves out clips that no audio event or sampler track uses "
				"and media that no clip uses. Media files that a sample editor edit or offline processing replaced on "
				"a "
				"clip, and that no clip uses any more, are always left out. currentVersionsOnly and skipVideo have "
				"no effect until clips have versions and projects have video. activate opens the backup once it is "
				"done, unless the project changed meanwhile, a recording runs or its takes are still on their way, "
				"whose take the backup would drop. The backup runs as a job: this returns at once, "
				"job.progress and job.finished events follow, and job.cancel stops it and removes what it wrote. A "
				"folder that a running job writes into can't be used. The job's result is {file, files, missing, "
				"outdatedPlugins, activated, activationError}: missing lists the media files ({media, path}) and "
				"freeze files ({track, "
				"path}) and track pictures ({track, path, picture: true}) that couldn't be read and keep their old "
				"paths, and the files ({path}) and folders ({path, "
				"folder: true}) of the Mixdown folder that couldn't be read and were left out; outdatedPlugins is as "
				"project.save's, and with any the backup isn't opened; activated says whether the backup was "
				"opened, and activationError why not, if it was asked to be.",
				objectSchema({{"folder", stringSchema}, {"name", stringSchema}, {"minimize", booleanSchema},
								 {"handles", numberSchema}, {"removeUnused", booleanSchema},
								 {"currentVersionsOnly", booleanSchema}, {"skipVideo", booleanSchema},
								 {"skipMixdown", booleanSchema}, {"activate", booleanSchema}},
					{"folder"}),
				objectSchema({{"job", Jobs::schema()}}, {"job"}), false},
			[this, &jobs](CommandContext& context)
			{
				const Json& parameters = context.parameters();
				BackupOptions options;
				options.folder = parameters.at("folder").get<std::string>();
				require(!options.folder.empty(), "folder must not be empty");
				const std::filesystem::path folder = std::filesystem::u8path(options.folder);
				require(!jobs.writesInto(folder),
					"a running job writes into " + options.folder + ": choose another folder or wait for it");
				std::error_code error;
				if (std::filesystem::exists(folder, error))
				{
					require(std::filesystem::is_directory(folder, error), "folder " + options.folder + " is a file");
					require(std::filesystem::directory_iterator(folder, error) == std::filesystem::directory_iterator(),
						"choose an empty or a new folder: " + options.folder + " isn't empty");
				}
				std::vector<ObjectId> outdated;
				// The project as it is now, for the job's thread.
				auto project = std::make_shared<Project>(asSaved(&outdated));
				if (parameters.contains("name"))
				{
					options.name = parameters.at("name").get<std::string>();
					const std::string problem = fileNameProblem(options.name);
					require(problem.empty(), problem);
					project->name = options.name;
				}
				else
				{
					options.name = backupName();
				}
				options.minimize = parameters.value("minimize", false);
				options.handles = parameters.value("handles", 1.0);
				require(options.handles >= 0.0, "handles must not be negative");
				options.removeUnused = parameters.value("removeUnused", false);
				options.currentVersionsOnly = parameters.value("currentVersionsOnly", false);
				options.skipVideo = parameters.value("skipVideo", false);
				if (!projectFolder().empty() && !parameters.value("skipMixdown", false))
					options.mixdownFolder = (projectFolder() / "Mixdown").u8string();
				const bool activate = parameters.value("activate", false);

				// Opening the backup replaces the project, so only if it is still as it was backed up.
				const uint64_t revision = m_revision;
				return Json{{"job",
					jobs.start(
						"project.backup",
						[project = std::shared_ptr<const Project>(std::move(project)), options, activate, revision,
							outdated = std::move(outdated)](JobContext& job)
						{
							Json result = backupProject(*project, options, job);
							result["activated"] = false;
							result["activationError"] = nullptr;
							result["outdatedPlugins"] = outdated;
							if (activate && !outdated.empty())
							{
								result["activationError"] =
									"the backup wasn't opened: not all plugins told their settings in time, so it may "
									"lack changes that the project has";
							}
							else if (activate)
							{
								try
								{
									job.command("project.load", {{"path", result.at("file")}, {"revision", revision}});
									result["activated"] = true;
								}
								catch (const CommandError& error)
								{
									result["activationError"] =
										std::string("the backup wasn't opened: ") + error.what();
								}
							}
							return result;
						},
						folder)}};
			});
	}

}
