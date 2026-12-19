// SPDX-License-Identifier: GPL-3.0-or-later
// Sampler tracks (#180, reference manual pp. 143-144, 710-738): instrument tracks whose channel plays the built-in
// sampler (processors::Sampler) and names the pool clip it plays (Channel::sample). Its settings are the instrument's
// parameters (parameter.set); the commands here make sampler tracks and load and normalize their samples, each one
// undo step that changes nothing if it fails (ProjectModel::addEdit), and find the sample's zero crossings.
#include "engine/document/samplertrack.h"

#include "engine/analysis/onsets.h"
#include "engine/document/document.h"
#include "engine/document/projectmodel.h"
#include "engine/document/serialize.h"
#include "engine/document/snap.h"
#include "engine/dsp/delay.h"
#include "engine/dsp/timestretch.h"
#include "engine/engine.h"
#include "engine/processors/builtin.h"
#include "engine/processors/sampler.h"
#include "engine/time/tempomap.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <initializer_list>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

namespace gnubase::engine
{
	namespace
	{
		using processors::Sampler;

		void require(bool condition, const std::string& message)
		{
			if (!condition)
				throw CommandError(message);
		}

		Json objectSchema(Json properties, const std::vector<std::string>& required = {})
		{
			return {{"type", "object"}, {"properties", std::move(properties)}, {"required", required},
				{"additionalProperties", false}};
		}

		// The channel of a sampler track.
		Channel& samplerChannel(Project& project, ObjectId trackId)
		{
			const auto track = project.trackById.find(trackId);
			require(track != project.trackById.end(), "no track " + std::to_string(trackId));
			const auto channel = project.channels.find(track->second.channel);
			require(channel != project.channels.end() && channel->second.instrument == "sampler",
				"track " + std::to_string(trackId) + " is no sampler track");
			return channel->second;
		}

		double parameter(const Channel& channel, uint32_t id, double defaultValue)
		{
			const auto found = channel.instrumentParameters.find(id);
			return found != channel.instrumentParameters.end() ? found->second : defaultValue;
		}

		// The frames of the sampler's file of frames that Trim Sample leaves it (p. 715).
		processors::TrimmedFrames trimmed(const Channel& channel, int64_t frames)
		{
			return processors::trimmedFrames(parameter(channel, processors::g_samplerTrimStart, 0.0),
				parameter(channel, processors::g_samplerTrimEnd, 1.0), frames);
		}

		// The stretch ratio the sampler's warp settings ask for at tempo (p. 718): 1 without Warp, else the sample's
		// tempo over the project's with Sync or the inverse of Speed, clamped to the stretcher's range.
		double warpRatio(const Channel& channel, double tempo)
		{
			if (parameter(channel, Sampler::Warp, 0.0) < 0.5)
				return 1.0;
			const double ratio = parameter(channel, Sampler::WarpSync, 0.0) >= 0.5
				? parameter(channel, Sampler::WarpTempo, 120.0) / std::max(tempo, 1e-9)
				: 100.0 / std::max(parameter(channel, Sampler::WarpSpeed, 100.0), 1e-9);
			return std::clamp(ratio, dsp::g_minStretchRatio, dsp::g_maxStretchRatio);
		}

		// Manual slicing's markers (p. 720), sorted, as shares of the sample.
		std::vector<double> sliceMarkers(const Channel& channel)
		{
			const int count = std::clamp(
				static_cast<int>(std::lround(parameter(channel, processors::g_samplerSliceMarkerCount, 0.0))), 0,
				processors::g_samplerMaxSliceMarkers);
			std::vector<double> markers;
			markers.reserve(static_cast<size_t>(count));
			for (int index = 0; index < count; ++index)
				markers.push_back(std::clamp(parameter(channel, processors::samplerSliceMarker(index), 0.0), 0.0, 1.0));
			std::sort(markers.begin(), markers.end());
			return markers;
		}

		// The grid's note value by its name, as processor.list lists it, or -1.
		int gridNote(const std::string& name)
		{
			const auto& notes = dsp::Delay::noteValues();
			for (size_t index = 0; index < notes.size(); ++index)
				if (name == notes[index].name)
					return static_cast<int>(index);
			return -1;
		}

		Json noteNames()
		{
			Json names = Json::array();
			for (const dsp::Delay::NoteValue& note : dsp::Delay::noteValues())
				names.push_back(note.name);
			return names;
		}

		// The warp modes by their command names, in the order of the sampler's Warp mode parameter.
		const Json& warpModeNames()
		{
			static const Json names = Json::array({"music", "solo", "spectral", "spectralHd", "spectralVocal"});
			return names;
		}

		// The slicing modes by their command names, in the order of the sampler's Slice mode parameter.
		const Json& slicingModeNames()
		{
			static const Json names = Json::array({"equal", "grid", "manual", "transient", "transientGrid"});
			return names;
		}

		// The slicing mode by its command name, or -1.
		int slicingMode(const std::string& name)
		{
			const Json& names = slicingModeNames();
			const auto found = std::find(names.begin(), names.end(), name);
			return found == names.end() ? -1 : static_cast<int>(found - names.begin());
		}

		// Sets the sampler's slice markers: the sorted, distinct shares of the sample (p. 720).
		void setSliceMarkers(Channel& channel, std::vector<double> markers)
		{
			std::sort(markers.begin(), markers.end());
			markers.erase(
				std::unique(markers.begin(), markers.end(), [](double x, double y) { return std::abs(x - y) <= 1e-9; }),
				markers.end());
			for (int index = 0; index < processors::g_samplerMaxSliceMarkers; ++index)
			{
				const uint32_t id = processors::samplerSliceMarker(index);
				if (index < static_cast<int>(markers.size()))
					channel.instrumentParameters[id] = markers[static_cast<size_t>(index)];
				else
					channel.instrumentParameters.erase(id);
			}
			channel.instrumentParameters[processors::g_samplerSliceMarkerCount] = static_cast<double>(markers.size());
		}

		// Sets one envelope's nodes (reference manual pp. 722-727): the node count, the sustain node and each node's
		// time and level as the channel's parameters, the ones of the nodes that went away taken out. The amp
		// envelope's first four nodes are its attack, sustain and release nodes, which Attack, Decay, Sustain and
		// Release set (p. 726), so they must be at 0 and 0, 1, the sustain level and 0 (levels), and their times set
		// those.
		void setEnvelope(Channel& channel, int envelope, const Json& nodes, int sustain)
		{
			const bool amp = envelope == processors::AmpEnvelope;
			const size_t minimum = amp ? 4 : 1;
			require(nodes.is_array() && nodes.size() >= minimum && nodes.size() <= processors::g_samplerEnvelopeNodes,
				"nodes must have " + std::to_string(minimum) + " to " +
					std::to_string(processors::g_samplerEnvelopeNodes) + " nodes");
			std::vector<std::pair<double, double>> values;
			for (const Json& node : nodes)
			{
				require(node.is_object() && node.contains("time") && node.contains("level") &&
						node.at("time").is_number() && node.at("level").is_number(),
					"each node needs a time (seconds) and a level");
				const double time = node.at("time").get<double>();
				const double level = node.at("level").get<double>();
				require(time >= 0.0 && time <= 100.0, "a node's time must be 0 to 100 seconds");
				require(level >= 0.0 && level <= 1.0, "a node's level must be 0 to 1");
				require(values.empty() || time >= values.back().first, "the nodes' times must not decrease");
				values.emplace_back(time, level);
			}
			require(sustain >= 0 && sustain < static_cast<int>(values.size()), "sustain must be a node's index");
			auto& parameters = channel.instrumentParameters;
			if (amp)
			{
				require(values[0].first == 0.0 && values[0].second == 0.0 && values[1].second == 1.0 &&
						values[3].second == 0.0,
					"the amp envelope's first node is at time 0 and level 0, its second is at level 1 and its fourth "
					"at level 0");
				// Seconds to milliseconds, a rounding off the longest of ten seconds still counting as it.
				const auto milliseconds = [](double seconds)
				{
					require(seconds <= 10.0 + 1e-9,
						"the amp envelope's attack, decay and release must not be longer than 10 seconds");
					return std::min(seconds * 1000.0, 10000.0);
				};
				const double attack = milliseconds(values[1].first);
				const double decay = milliseconds(values[2].first - values[1].first);
				const double release = milliseconds(values[3].first - values[2].first);
				parameters[Sampler::Attack] = attack;
				parameters[Sampler::Decay] = decay;
				parameters[Sampler::Sustain] = values[2].second * 100.0;
				parameters[Sampler::Release] = release;
			}
			const auto count = static_cast<int>(values.size());
			double stored = amp ? 4.0 : 2.0; // the sampler's defaults
			if (const auto found = parameters.find(processors::envelopeNodeCount(envelope)); found != parameters.end())
				stored = found->second;
			const int old = static_cast<int>(std::lround(stored));
			parameters[processors::envelopeNodeCount(envelope)] = count;
			parameters[processors::envelopeSustainNode(envelope)] = sustain;
			for (int node = 0; node < std::max(count, old); ++node)
			{
				const uint32_t time = processors::envelopeNodeTime(envelope, node);
				const uint32_t level = processors::envelopeNodeLevel(envelope, node);
				if (node < count && (!amp || node >= 4))
				{
					parameters[time] = values[static_cast<size_t>(node)].first;
					parameters[level] = values[static_cast<size_t>(node)].second;
				}
				else
				{
					parameters.erase(time);
					parameters.erase(level);
				}
			}
		}

		// The markers of transient slicing (p. 720): the sample's transients (analysis::OnsetDetector) between Start
		// and End whose peak reaches the Threshold, at least Min length from the marker before and from End, and in
		// Transient + Grid mode within Grid catch percent of a grid note value from a line of the grid that starts at
		// Start, as Grid mode cuts it. Shares of the trimmed sample, counted from its end with Reverse like Start and
		// End.
		std::vector<double> transientMarkers(const Channel& channel, const processors::Sample& sample)
		{
			const processors::TrimmedFrames trim = trimmed(channel, sample.frames());
			if (trim.frames <= 0)
				return {};
			const int channels = sample.right.empty() ? 1 : 2;
			analysis::OnsetDetector detector(sample.sampleRate, channels);
			constexpr int64_t block = 4096;
			std::vector<float> interleaved;
			for (int64_t at = 0; at < trim.frames; at += block)
			{
				const int64_t count = std::min(block, trim.frames - at);
				interleaved.clear();
				for (int64_t frame = 0; frame < count; ++frame)
				{
					interleaved.push_back(sample.left[static_cast<size_t>(trim.from + at + frame)]);
					if (channels > 1)
						interleaved.push_back(sample.right[static_cast<size_t>(trim.from + at + frame)]);
				}
				detector.feed(interleaved.data(), static_cast<size_t>(count));
			}
			const auto frames = static_cast<double>(trim.frames);
			const bool reverse = parameter(channel, Sampler::Reverse, 0.0) >= 0.5;
			const double start = parameter(channel, Sampler::Start, 0.0);
			const double end = parameter(channel, Sampler::End, 1.0);
			const double threshold = parameter(channel, Sampler::SliceThreshold, -40.0);
			const double shortest =
				parameter(channel, Sampler::SliceMinLength, 50.0) / 1000.0 * sample.sampleRate / frames;
			const bool onGrid = std::lround(parameter(channel, Sampler::SliceMode, 0.0)) == 4;
			const auto& notes = dsp::Delay::noteValues();
			const int note = std::clamp(static_cast<int>(std::lround(parameter(channel, Sampler::Grid, 4.0))), 0,
				static_cast<int>(notes.size()) - 1);
			const double step = notes[static_cast<size_t>(note)].quarters * 60.0 /
				parameter(channel, Sampler::SampleTempo, 120.0) * sample.sampleRate / frames;
			const double caught = parameter(channel, Sampler::SliceGridCatch, 25.0) / 100.0 * step;
			std::vector<double> shares;
			for (const analysis::Onset& onset : detector.finish())
				if (onset.peak >= threshold)
					shares.push_back(reverse ? 1.0 - (static_cast<double>(onset.frame) / frames)
											 : static_cast<double>(onset.frame) / frames);
			std::sort(shares.begin(), shares.end());
			std::vector<double> markers;
			double before = start;
			for (const double share : shares)
			{
				if (share <= start || share >= end || share - before < shortest || end - share < shortest ||
					(onGrid && step > 0.0 &&
						std::abs(((share - start) / step) - std::round((share - start) / step)) * step > caught))
					continue;
				markers.push_back(share);
				before = share;
				if (markers.size() >= static_cast<size_t>(processors::g_samplerMaxSliceMarkers))
					break;
			}
			return markers;
		}

		// In a transient slice mode, sets the sampler's markers to the transients of its sample. A missing sample is an
		// error when strict, else it leaves the markers.
		void findTransients(Project& project, Channel& channel, bool strict)
		{
			if (std::lround(parameter(channel, Sampler::SliceMode, 0.0)) < 3)
				return;
			require(channel.sample != 0 || !strict, "the sampler has no sample");
			if (channel.sample == 0)
				return;
			const std::string& path = project.media.at(project.clips.at(channel.sample).media).path;
			const std::shared_ptr<const processors::Sample> sample = processors::sharedSample(path);
			require(sample->frames() > 0 || !strict, "the sample's file " + path + " is missing or can't be read");
			if (sample->frames() > 0)
				setSliceMarkers(channel, transientMarkers(channel, *sample));
		}

		// Loads the section into the sampler: its clip, and its start and end as the sampler's, in both its A and B
		// settings. Settings that aren't kept go back to their defaults, the B ones to a copy of A.
		void load(Project& project, Channel& channel, const SampleSection& section, bool keepSettings)
		{
			channel.sample = section.clip;
			if (!keepSettings)
			{
				channel.instrumentParameters.clear();
				channel.settingsB = false;
				channel.otherParameters.reset();
			}
			const auto length = static_cast<double>(section.length);
			const double start = static_cast<double>(section.start) / length;
			const double end = static_cast<double>(section.end) / length;
			const auto reset = [start, end](std::map<uint32_t, double>& settings)
			{
				// The sample's own settings are the new sample's (Lock Parameter Settings, p. 715).
				for (const uint32_t id : std::initializer_list<uint32_t>{Sampler::RootKey, Sampler::LoopStart,
						 Sampler::LoopEnd, Sampler::FadeIn, Sampler::FadeOut, Sampler::LoopCrossfade, Sampler::Start,
						 Sampler::End, Sampler::SampleTempo, Sampler::WarpTempo, processors::g_samplerTrimStart,
						 processors::g_samplerTrimEnd, processors::g_samplerSliceMarkerCount})
					settings.erase(id);
				for (int marker = 0; marker < processors::g_samplerMaxSliceMarkers; ++marker)
					settings.erase(processors::samplerSliceMarker(marker));
				if (start > 0.0)
					settings[Sampler::Start] = start;
				if (end < 1.0)
					settings[Sampler::End] = end;
			};
			reset(channel.instrumentParameters);
			if (channel.otherParameters)
				reset(*channel.otherParameters);
			// Slice playback slices the new sample by itself in a transient mode (p. 720), in A and in B.
			findTransients(project, channel, false);
			if (channel.otherParameters)
			{
				std::swap(channel.instrumentParameters, *channel.otherParameters);
				findTransients(project, channel, false);
				std::swap(channel.instrumentParameters, *channel.otherParameters);
			}
		}

		// Trims one of the sampler's settings (A or B) to the file's shares start to end: the positions stay where they
		// are in the file, within the new ends, and the fades and the loop's crossfade keep their lengths. Reversed,
		// positions count from the sample's end.
		void retrim(std::map<uint32_t, double>& settings, double start, double end)
		{
			const auto value = [&settings](uint32_t id)
			{
				const auto found = settings.find(id);
				if (found != settings.end())
					return found->second;
				const processors::BuiltinInfo* info = processors::findBuiltin("sampler");
				const processors::ParameterInfo* parameter =
					info != nullptr ? processors::findParameter(*info, id) : nullptr;
				return parameter != nullptr ? parameter->defaultValue : 0.0;
			};
			const double from = value(processors::g_samplerTrimStart);
			const double to = value(processors::g_samplerTrimEnd);
			const bool reverse = value(Sampler::Reverse) >= 0.5;
			for (const uint32_t id : {Sampler::Start, Sampler::End, Sampler::LoopStart, Sampler::LoopEnd})
			{
				const double share = reverse ? 1.0 - value(id) : value(id);
				const double moved = std::clamp((from + (share * (to - from)) - start) / (end - start), 0.0, 1.0);
				settings[id] = reverse ? 1.0 - moved : moved;
			}
			for (const uint32_t id : {Sampler::FadeIn, Sampler::FadeOut, Sampler::LoopCrossfade})
				settings[id] = std::clamp(value(id) * (to - from) / (end - start), 0.0, 1.0);
			// The manual slice markers stay where they are in the file too.
			const int markers = std::clamp(static_cast<int>(std::lround(value(processors::g_samplerSliceMarkerCount))),
				0, processors::g_samplerMaxSliceMarkers);
			for (int index = 0; index < markers; ++index)
			{
				const uint32_t id = processors::samplerSliceMarker(index);
				const double share = reverse ? 1.0 - value(id) : value(id);
				const double moved = std::clamp((from + (share * (to - from)) - start) / (end - start), 0.0, 1.0);
				settings[id] = reverse ? 1.0 - moved : moved;
			}
			settings[processors::g_samplerTrimStart] = start;
			settings[processors::g_samplerTrimEnd] = end;
		}

		// The command's parameters with a file's clip in place of path, in the pool folder Sampler Tracks (p. 710).
		Json samplerClip(ProjectModel& model, Project& project, CommandContext& context)
		{
			const Json parameters = withSampleClip(model, project, context.parameters(), context);
			if (context.parameters().contains("path"))
				model.runEdit("clip.set", project,
					{{"clip", parameters.at("clip")}, {"folder", samplerPoolFolder(project, &context)}}, context);
			return parameters;
		}

		Json result(const Project& project, const Channel& channel, CommandContext& context)
		{
			Json json = {{"channel", toJson(channel)}};
			context.emit("channel.changed", json);
			json["track"] = toJson(project.trackById.at(channel.track));
			return json;
		}
	}

	std::string numberedTrackName(const Project& project, const std::string& prefix)
	{
		std::set<std::string> taken;
		for (const auto& entry : project.trackById)
			taken.insert(entry.second.name);
		for (int number = 1;; ++number)
		{
			const std::string digits = std::to_string(number);
			std::string name = prefix;
			name.append(digits.size() < 2 ? " 0" : " ").append(digits);
			if (taken.count(name) == 0)
				return name;
		}
	}

	SampleSection sampleSection(const Project& project, const Json& parameters)
	{
		require(parameters.contains("event") != parameters.contains("clip"), "give one of event, clip and path");
		SampleSection section;
		if (parameters.contains("event"))
		{
			const auto id = parameters.at("event").get<ObjectId>();
			const auto event = project.audioEvents.find(id);
			require(event != project.audioEvents.end(), "no audio event " + std::to_string(id));
			section.clip = event->second.clip;
			section.start = event->second.offset;
			section.end = event->second.offset + event->second.length;
		}
		else
		{
			section.clip = parameters.at("clip").get<ObjectId>();
			require(project.clips.count(section.clip) != 0, "no clip " + std::to_string(section.clip));
		}
		section.length = project.media.at(project.clips.at(section.clip).media).length;
		if (parameters.contains("clip"))
			section.end = section.length;
		section.start = parameters.value("start", section.start);
		section.end = parameters.value("end", section.end);
		require(section.start >= 0 && section.start < section.end && section.end <= section.length,
			"start and end must be within the clip, start before end");
		return section;
	}

	ObjectId topPoolFolder(Project& project, const std::string& name, CommandContext* context)
	{
		for (const auto& [id, each] : project.poolFolders)
			if (each.parent == 0 && each.name == name)
				return id;
		PoolFolder folder;
		folder.id = project.newId();
		folder.name = name;
		project.poolFolders[folder.id] = folder;
		if (context != nullptr)
			context->emit("poolFolder.added", {{"folder", toJson(folder)}});
		return folder.id;
	}

	ObjectId samplerPoolFolder(Project& project, CommandContext* context)
	{
		return topPoolFolder(project, "Sampler Tracks", context);
	}

	Json withSampleClip(ProjectModel& model, Project& project, const Json& parameters, CommandContext& context)
	{
		if (!parameters.contains("path"))
			return parameters;
		require(!parameters.contains("event") && !parameters.contains("clip"), "give one of event, clip and path");
		const Json media = model.runEdit("media.add", project, {{"path", parameters.at("path")}}, context);
		Json changed = parameters;
		changed.erase("path");
		changed["clip"] =
			model.runEdit("clip.add", project, {{"media", media.at("media").at("id")}}, context).at("clip").at("id");
		return changed;
	}

	void registerSamplerCommands(ProjectModel& model, Engine& engine)
	{
		const Json integer = {{"type", "integer"}};
		const Json number = {{"type", "number"}};
		const Json resultSchema =
			objectSchema({{"track", {{"type", "object"}}}, {"channel", {{"type", "object"}}}}, {"track", "channel"});
		const std::string sectionText =
			"The sample is a pool clip, clip, the clip of the audio event event, or an audio file, path, which goes "
			"into the pool as a clip, in the pool folder Sampler Tracks, which is made if the pool has none (p. 710), "
			"from start to end in the clip's frames (default: the event's or the whole clip).";

		model.addEdit(engine,
			{"sampler.create", 1,
				"Creates a sampler track (reference manual pp. 143-144, 711): an instrument track whose channel plays "
				"the built-in sampler, named name (default: Sampler and a number), at the end of the track list or as "
				"track.add places it with parent and index, playing into output as track.add's does, from midiInput as "
				"channel.set's (default all, p. 144), with the Event Type eventType as track.set's (p. 144). " +
					sectionText +
					" Without a sample it starts empty. The sample's start and end are the sampler's Start and End "
					"parameters, shares of the clip. Emits track.added and channel.changed, and for path media.added, "
					"clip.added, clip.changed and, when it makes the folder, poolFolder.added. Returns the track and "
					"its channel.",
				objectSchema({{"event", integer}, {"clip", integer}, {"path", {{"type", "string"}}}, {"start", integer},
					{"end", integer}, {"name", {{"type", "string"}}}, {"parent", integer}, {"index", integer},
					{"output", integer}, {"midiInput", {{"type", "string"}}},
					{"eventType", {{"type", "string"}, {"enum", Json::array({"midiPart", "pattern"})}}}}),
				resultSchema, false},
			"Create sampler track",
			[&model](Project& project, CommandContext& context)
			{
				const Json parameters = samplerClip(model, project, context);
				const bool sample = parameters.contains("event") || parameters.contains("clip");
				require(sample || (!parameters.contains("start") && !parameters.contains("end")),
					"start and end need event, clip or path");
				const SampleSection section = sample ? sampleSection(project, parameters) : SampleSection();
				Json track = {
					{"type", "instrument"}, {"instrument", "sampler"}, {"name", numberedTrackName(project, "Sampler")}};
				for (const char* key : {"name", "parent", "index", "output", "eventType"})
					if (parameters.contains(key))
						track[key] = parameters.at(key);
				const Json added = model.runEdit("track.add", project, track, context);
				Channel& channel = project.channels.at(added.at("channel").at("id").get<ObjectId>());
				if (sample)
					load(project, channel, section, false);
				if (parameters.contains("midiInput")) // channel.set checks it
					model.runEdit("channel.set", project,
						{{"channel", channel.id}, {"midiInput", parameters.at("midiInput")}}, context);
				return result(project, channel, context);
			});

		model.addEdit(engine,
			{"sampler.load", 1,
				"Loads a sample into a sampler track (reference manual p. 710; Apply Hot Swap, p. 716), in place of "
				"the one it has, while it plays. " +
					sectionText +
					" Its settings go back to their defaults and to A (p. 713), unless keepSettings (Lock Parameter "
					"Settings, p. 715) keeps those that aren't the sample's, in A and B: all but the root key, start, "
					"end, the fades and the loop's start, end and crossfade; a transient Slice mode finds the new "
					"sample's "
					"markers, in A and B. Emits channel.changed, and for path "
					"media.added, clip.added, clip.changed and, when it makes the folder, poolFolder.added. Returns "
					"the track and its channel.",
				objectSchema({{"track", integer}, {"event", integer}, {"clip", integer}, {"path", {{"type", "string"}}},
								 {"start", integer}, {"end", integer}, {"keepSettings", {{"type", "boolean"}}}},
					{"track"}),
				resultSchema, false},
			"Load sample",
			[&model](Project& project, CommandContext& context)
			{
				const Json parameters = samplerClip(model, project, context);
				Channel& channel = samplerChannel(project, parameters.at("track").get<ObjectId>());
				load(project, channel, sampleSection(project, parameters), parameters.value("keepSettings", false));
				return result(project, channel, context);
			});

		model.addEdit(engine,
			{"sampler.switchSettings", 1,
				"Switch between A/B Settings (reference manual p. 713): the sampler of a sampler track plays its other "
				"settings, the values of all its parameters, and keeps the ones it played for the next switch. B "
				"starts as a copy of A. The channel's settingsB tells which play. Loading a sample goes back to A, "
				"unless keepSettings, and another instrument drops both. Emits channel.changed. Returns the track and "
				"its channel.",
				objectSchema({{"track", integer}}, {"track"}), resultSchema, false},
			"Switch A/B settings",
			[](Project& project, CommandContext& context)
			{
				Channel& channel = samplerChannel(project, context.parameters().at("track").get<ObjectId>());
				std::map<uint32_t, double> other =
					channel.otherParameters ? std::move(*channel.otherParameters) : channel.instrumentParameters;
				channel.otherParameters = std::move(channel.instrumentParameters);
				channel.instrumentParameters = std::move(other);
				channel.settingsB = !channel.settingsB;
				return result(project, channel, context);
			});

		model.addEdit(engine,
			{"sampler.normalize", 1,
				"Normalize Sample (reference manual pp. 715, 735): sets the sampler's Sample gain parameter so that "
				"the highest peak between its Start and End, of the sample that Trim Sample leaves, reaches level "
				"(dBFS, default 0), within the parameter's "
				"range of -48 to 48 dB. Refused for a silent or missing sample. Emits channel.changed. Returns the "
				"track and its channel.",
				objectSchema({{"track", integer}, {"level", number}}, {"track"}), resultSchema, false},
			"Normalize sample",
			[](Project& project, CommandContext& context)
			{
				const Json& parameters = context.parameters();
				Channel& channel = samplerChannel(project, parameters.at("track").get<ObjectId>());
				require(channel.sample != 0, "the sampler has no sample");
				const double level = parameters.value("level", 0.0);
				require(level <= 0.0 && level >= -96.0, "level must be -96 to 0 dBFS");
				const std::string& path = project.media.at(project.clips.at(channel.sample).media).path;
				const std::shared_ptr<const processors::Sample> sample = processors::sharedSample(path);
				require(sample->frames() > 0, "the sample's file " + path + " is missing or can't be read");
				const processors::TrimmedFrames trim = trimmed(channel, sample->frames());
				const auto frames = static_cast<double>(trim.frames);
				// Reversed, the sampler counts Start and End from the sample's end.
				const bool reverse = parameter(channel, Sampler::Reverse, 0.0) >= 0.5;
				const double start = parameter(channel, Sampler::Start, 0.0);
				const double end = parameter(channel, Sampler::End, 1.0);
				const auto from =
					static_cast<size_t>(trim.from + std::llround(std::floor((reverse ? 1.0 - end : start) * frames)));
				const auto to =
					static_cast<size_t>(trim.from + std::llround(std::ceil((reverse ? 1.0 - start : end) * frames)));
				float peak = 0.0f;
				for (const std::vector<float>* data : {&sample->left, &sample->right})
					for (size_t i = from; i < std::min(to, data->size()); ++i)
						peak = std::max(peak, std::abs((*data)[i]));
				require(peak > 0.0f, "the sample is silent between its start and end");
				channel.instrumentParameters[Sampler::Gain] =
					std::clamp(level - (20.0 * std::log10(static_cast<double>(peak))), -48.0, 48.0);
				return result(project, channel, context);
			});

		model.addEdit(engine,
			{"sampler.trim", 1,
				"Trim Sample (reference manual p. 715): the sampler of a sampler track plays only a part of its "
				"sample from now on, from start to end, shares of the sample as Start and End are, counted from its "
				"end while Reverse is on (default: Start and End). With full, Revert to Full Sample: it plays the "
				"whole file again. Start, End and the loop's start and end stay where they are in the file, within "
				"the new sample, and the fades and the loop's crossfade keep their lengths, at most the whole sample; "
				"in both settings, A and B (p. 713). The sample is the part of the file between the parameters Trim "
				"start and Trim end, shares of the file, which a new sample resets. Refused in Slice playback mode "
				"and for a sampler without a sample. Emits channel.changed. Returns the track and its channel.",
				objectSchema({{"track", integer}, {"start", number}, {"end", number}, {"full", {{"type", "boolean"}}}},
					{"track"}),
				resultSchema, false},
			"Trim sample",
			[](Project& project, CommandContext& context)
			{
				const Json& parameters = context.parameters();
				Channel& channel = samplerChannel(project, parameters.at("track").get<ObjectId>());
				require(channel.sample != 0, "the sampler has no sample");
				require(parameter(channel, Sampler::PlaybackMode, 0.0) < 0.5,
					"Trim Sample isn't available in Slice playback mode");
				const bool full = parameters.value("full", false);
				require(!full || (!parameters.contains("start") && !parameters.contains("end")),
					"full takes no start and end");
				const double from = parameter(channel, processors::g_samplerTrimStart, 0.0);
				const double to = parameter(channel, processors::g_samplerTrimEnd, 1.0);
				double start = 0.0;
				double end = 1.0;
				if (!full)
				{
					const double first = parameters.value("start", parameter(channel, Sampler::Start, 0.0));
					const double last = parameters.value("end", parameter(channel, Sampler::End, 1.0));
					require(first >= 0.0 && first < last && last <= 1.0,
						"start and end must be shares of the sample, start before end");
					const bool reverse = parameter(channel, Sampler::Reverse, 0.0) >= 0.5;
					start = from + ((reverse ? 1.0 - last : first) * (to - from));
					end = from + ((reverse ? 1.0 - first : last) * (to - from));
				}
				const int64_t length = project.media.at(project.clips.at(channel.sample).media).length;
				require(processors::trimmedFrames(start, end, length).frames > 0,
					"the trimmed sample would have no frames");
				retrim(channel.instrumentParameters, start, end);
				if (channel.otherParameters)
					retrim(*channel.otherParameters, start, end);
				return result(project, channel, context);
			});

		const Json markerPositions = {{"type", "array"}, {"items", number}};
		model.addEdit(engine,
			{"sampler.slices", 1,
				"Sets how the sampler of a sampler track slices its sample (reference manual p. 720): mode equal, "
				"grid, "
				"manual, transient or transientGrid (Slice mode), slices (the equal mode's slice count), tempo (the "
				"sample's tempo in BPM, which grid mode sets the grid by, p. 714), grid (the grid mode's note value, "
				"as "
				"processor.list lists the sampler's Grid) and markers (the slice markers, shares of the sample from 0 "
				"to 1, counted from its end while Reverse is on, as Start and End are). The positions between the "
				"markers make the slices, up to 128. In the transient modes the markers are where the sample's "
				"transients are between Start and End: those whose peak reaches threshold (dBFS, -60 to 0), at least "
				"minLength ms (20 to 2000) from the marker before and from End, and with transientGrid within "
				"gridCatch percent (0 to 100) of the grid note value from a line of the grid that starts at Start. "
				"They are found again whenever the mode, threshold, minLength, gridCatch, tempo or grid is given in "
				"a transient mode, and with detect, e.g. after Start, End, Reverse or Trim Sample changed; markers "
				"given with them are the user's edit and replace the transients. The midi phrase "
				"(sampler.slicePhrase) and the slice playback follow them. Refused for a transient mode without a "
				"sample or with a file that is missing. Emits channel.changed. Returns the track and its channel.",
				objectSchema(
					{{"track", integer}, {"mode", {{"type", "string"}, {"enum", slicingModeNames()}}},
						{"slices", integer}, {"tempo", number}, {"grid", {{"type", "string"}, {"enum", noteNames()}}},
						{"markers", markerPositions}, {"threshold", number}, {"minLength", number},
						{"gridCatch", number}, {"detect", {{"type", "boolean"}}}},
					{"track"}),
				resultSchema, false},
			"Set sampler slicing",
			[](Project& project, CommandContext& context)
			{
				const Json& parameters = context.parameters();
				Channel& channel = samplerChannel(project, parameters.at("track").get<ObjectId>());
				bool given = false;
				bool detect = parameters.value("detect", false);
				if (parameters.contains("mode"))
				{
					const int mode = slicingMode(parameters.at("mode").get<std::string>());
					require(mode >= 0, "mode must be equal, grid, manual, transient or transientGrid");
					channel.instrumentParameters[Sampler::SliceMode] = mode;
					given = detect = true;
				}
				if (parameters.contains("slices"))
				{
					const auto slices = parameters.at("slices").get<int64_t>();
					require(slices >= 1 && slices <= processors::g_samplerMaxSlices,
						"slices must be 1 to " + std::to_string(processors::g_samplerMaxSlices));
					channel.instrumentParameters[Sampler::Slices] = static_cast<double>(slices);
					given = true;
				}
				if (parameters.contains("tempo"))
				{
					const double tempo = parameters.at("tempo").get<double>();
					require(tempo >= 10.0 && tempo <= 300.0, "tempo must be 10 to 300 BPM");
					channel.instrumentParameters[Sampler::SampleTempo] = tempo;
					given = detect = true;
				}
				if (parameters.contains("grid"))
				{
					const int note = gridNote(parameters.at("grid").get<std::string>());
					require(note >= 0, "grid must be one of the sampler's Grid note values");
					channel.instrumentParameters[Sampler::Grid] = note;
					given = detect = true;
				}
				for (const auto& [key, id, low, high] :
					{std::make_tuple("threshold", Sampler::SliceThreshold, -60.0, 0.0),
						std::make_tuple("minLength", Sampler::SliceMinLength, 20.0, 2000.0),
						std::make_tuple("gridCatch", Sampler::SliceGridCatch, 0.0, 100.0)})
					if (parameters.contains(key))
					{
						const double value = parameters.at(key).get<double>();
						require(value >= low && value <= high,
							std::string(key) + " must be " + std::to_string(static_cast<int>(low)) + " to " +
								std::to_string(static_cast<int>(high)));
						channel.instrumentParameters[id] = value;
						given = detect = true;
					}
				if (parameters.contains("markers"))
				{
					std::vector<double> markers;
					markers.reserve(parameters.at("markers").size());
					for (const Json& marker : parameters.at("markers"))
					{
						require(marker.is_number(), "markers must be numbers");
						const double share = marker.get<double>();
						require(share >= 0.0 && share <= 1.0, "markers must be shares of the sample, 0 to 1");
						markers.push_back(share);
					}
					require(markers.size() <= static_cast<size_t>(processors::g_samplerMaxSliceMarkers),
						"at most " + std::to_string(processors::g_samplerMaxSliceMarkers) + " markers");
					setSliceMarkers(channel, std::move(markers));
					given = true;
					detect = false; // the user's markers
				}
				require(given || detect,
					"give mode, slices, tempo, grid, markers, threshold, minLength, gridCatch or detect");
				if (detect)
					findTransients(project, channel, true);
				return result(project, channel, context);
			});

		model.addEdit(engine,
			{"sampler.envelope", 1,
				"Sets the nodes of one of the sampler's envelopes (reference manual pp. 722-727): envelope pitch, "
				"filter or amp, and nodes, up to 512 objects with a time (seconds from the note's start, 0 to 100, "
				"not decreasing) and a level (0 to 1), and the sustain node's index (default: the one before, kept "
				"within the nodes). The amp envelope needs at least four nodes, whose first four are its attack, "
				"sustain and release nodes (p. 726): the first at time 0 and level 0, the second at level 1, the "
				"fourth at level 0, and their times and the third's level set Attack, Decay, Release and Sustain. The "
				"nodes are the instrument's parameters like the others, so they are part of the A/B settings. Emits "
				"channel.changed. Returns the track and its channel.",
				objectSchema(
					{{"track", integer}, {"envelope", {{"type", "string"}, {"enum", {"pitch", "filter", "amp"}}}},
						{"nodes",
							{{"type", "array"},
								{"items", objectSchema({{"time", number}, {"level", number}}, {"time", "level"})}}},
						{"sustain", integer}},
					{"track", "envelope", "nodes"}),
				resultSchema, false},
			"Edit sampler envelope",
			[](Project& project, CommandContext& context)
			{
				const Json& parameters = context.parameters();
				Channel& channel = samplerChannel(project, parameters.at("track").get<ObjectId>());
				const std::string name = parameters.at("envelope").get<std::string>();
				require(name == "pitch" || name == "filter" || name == "amp", "envelope must be pitch, filter or amp");
				int envelope = processors::AmpEnvelope;
				if (name == "pitch")
					envelope = processors::PitchEnvelope;
				else if (name == "filter")
					envelope = processors::FilterEnvelope;
				int current = envelope == processors::AmpEnvelope ? 2 : 1; // the sampler's defaults
				if (const auto stored = channel.instrumentParameters.find(processors::envelopeSustainNode(envelope));
					stored != channel.instrumentParameters.end())
					current = static_cast<int>(std::lround(stored->second));
				const int count = static_cast<int>(parameters.at("nodes").size());
				const int sustain = parameters.contains("sustain") ? parameters.at("sustain").get<int>()
																   : std::clamp(current, 0, std::max(count - 1, 0));
				setEnvelope(channel, envelope, parameters.at("nodes"), sustain);
				return result(project, channel, context);
			});

		model.addEdit(engine,
			{"sampler.warp", 1,
				"Sets how the sampler of a sampler track warps its sample (reference manual p. 718): with warp it "
				"plays the sample time-stretched, and with sync the stretch follows the project tempo (the speed is "
				"100% at the sample's tempo), instead of speed, a percentage of the sample's own rate. tempo is the "
				"sample's own tempo in BPM (10 to 300) that sync measures against, speed is 12.5 to 400%. The stretch "
				"ratio is the sample's tempo over the project's with sync, else the inverse of speed, clamped to the "
				"stretcher's range of 0.1 to 10. mode is the warp mode (p. 718): music, solo, spectral, spectralHd or "
				"spectralVocal (default spectral), which picks the stretching algorithm, and formant (-24 to 24 "
				"semitones, p. 719) shifts the sample's formants, in every mode but music. Emits channel.changed. "
				"Returns the track and its channel.",
				objectSchema({{"track", integer}, {"warp", {{"type", "boolean"}}}, {"sync", {{"type", "boolean"}}},
								 {"tempo", number}, {"speed", number},
								 {"mode", {{"type", "string"}, {"enum", warpModeNames()}}}, {"formant", number}},
					{"track"}),
				resultSchema, false},
			"Set sampler warp",
			[](Project& project, CommandContext& context)
			{
				const Json& parameters = context.parameters();
				Channel& channel = samplerChannel(project, parameters.at("track").get<ObjectId>());
				const bool warp = parameters.value("warp", false);
				const bool sync = parameters.value("sync", false);
				const double tempo = parameters.value("tempo", 120.0);
				const double speed = parameters.value("speed", 100.0);
				require(tempo >= 10.0 && tempo <= 300.0, "tempo must be 10 to 300 BPM");
				require(speed >= 12.5 && speed <= 400.0, "speed must be 12.5 to 400%");
				bool given = false;
				if (parameters.contains("warp"))
				{
					channel.instrumentParameters[Sampler::Warp] = warp ? 1.0 : 0.0;
					given = true;
				}
				if (parameters.contains("sync"))
				{
					channel.instrumentParameters[Sampler::WarpSync] = sync ? 1.0 : 0.0;
					given = true;
				}
				if (parameters.contains("tempo"))
				{
					channel.instrumentParameters[Sampler::WarpTempo] = tempo;
					given = true;
				}
				if (parameters.contains("speed"))
				{
					channel.instrumentParameters[Sampler::WarpSpeed] = speed;
					given = true;
				}
				if (parameters.contains("mode"))
				{
					const Json& names = warpModeNames();
					const auto found = std::find(names.begin(), names.end(), parameters.at("mode"));
					require(found != names.end(), "mode must be music, solo, spectral, spectralHd or spectralVocal");
					channel.instrumentParameters[Sampler::WarpMode] = static_cast<double>(found - names.begin());
					given = true;
				}
				if (parameters.contains("formant"))
				{
					const double formant = parameters.at("formant").get<double>();
					require(formant >= -24.0 && formant <= 24.0, "formant must be -24 to 24 semitones");
					channel.instrumentParameters[Sampler::WarpFormant] = formant;
					given = true;
				}
				require(given, "give warp, sync, tempo, speed, mode or formant");
				return result(project, channel, context);
			});

		model.addEdit(engine,
			{"sampler.slicePhrase", 1,
				"Drag MIDI Phrase to Project (reference manual pp. 720, 735-736): a MIDI part that plays the slices of "
				"a "
				"sampler track in Slice playback mode in their order, on target (a MIDI or instrument track, default "
				"the sampler track) from position (ticks, default the cursor). Each slice is a note at full velocity, "
				"on its key from the root key up, as long as the slice plays at the sample's own rate at the project's "
				"tempo there, so the part plays the sample from Start to End as it is; slices above key 127 get no "
				"note. Refused outside Slice playback mode and for a sampler without a sample. Emits midiPart.added "
				"and "
				"note.added. Returns the part.",
				objectSchema({{"track", integer}, {"target", integer}, {"position", integer}}, {"track"}),
				objectSchema({{"part", {{"type", "object"}}}}, {"part"}), false},
			"Add MIDI phrase",
			[&model](Project& project, CommandContext& context)
			{
				const Json& parameters = context.parameters();
				const Channel& channel = samplerChannel(project, parameters.at("track").get<ObjectId>());
				require(channel.sample != 0, "the sampler has no sample");
				require(parameter(channel, Sampler::PlaybackMode, 0.0) >= 0.5,
					"Drag MIDI Phrase to Project needs Slice playback mode");
				const auto targetId = parameters.value("target", channel.track);
				const auto found = project.trackById.find(targetId);
				require(found != project.trackById.end(), "no track " + std::to_string(targetId));
				const Track& target = found->second;
				require(target.type == TrackType::Midi || target.type == TrackType::Instrument,
					"the phrase goes onto a MIDI or instrument track");
				const time::Ticks at = parameters.contains("position")
					? parameters.at("position").get<time::Ticks>()
					: time::toTicks(
						  {time::TimeBase::Linear, context.call("transport.get").at("position").get<int64_t>()},
						  project.tempo, project.sampleRate);
				require(at >= 0, "position must not be before the project start");

				// The slices as the sampler cuts them (processors::samplerSliceBoundaries): equal parts from Start to
				// End of the trimmed sample, a grid at the sample's tempo, or the manual markers, each at the sample's
				// own rate.
				const MediaFile& media = project.media.at(project.clips.at(channel.sample).media);
				const processors::TrimmedFrames trim = trimmed(channel, media.length);
				// A warped sample plays longer or shorter than its file, so its slices and the phrase at that tempo do
				// too (p. 718).
				const double seconds =
					(static_cast<double>(trim.frames) / media.sampleRate) * warpRatio(channel, project.tempo.bpmAt(at));
				const std::vector<double> markers = sliceMarkers(channel);
				const auto& noteValues = dsp::Delay::noteValues();
				const int grid = std::clamp(static_cast<int>(std::lround(parameter(channel, Sampler::Grid, 4.0))), 0,
					static_cast<int>(noteValues.size()) - 1);
				std::array<double, processors::g_samplerMaxSlices + 1> boundaries{};
				const int slices = processors::samplerSliceBoundaries(
					static_cast<int>(std::lround(parameter(channel, Sampler::SliceMode, 0.0))),
					static_cast<int>(std::lround(parameter(channel, Sampler::Slices, 16.0))),
					noteValues[static_cast<size_t>(grid)].quarters, parameter(channel, Sampler::SampleTempo, 120.0),
					markers.data(), static_cast<int>(markers.size()), parameter(channel, Sampler::Start, 0.0),
					parameter(channel, Sampler::End, 1.0), seconds, boundaries.data());
				const auto root = static_cast<int>(std::round(parameter(channel, Sampler::RootKey, 60.0)));
				const double from = project.tempo.toSecondsExact(static_cast<double>(at));
				const double base = seconds * boundaries[0];
				const auto tick = [&](int slice)
				{ return std::llround(project.tempo.toTicksExact(from + (seconds * boundaries[slice]) - base)) - at; };
				require(tick(slices) > 0, "the slices are too short for a part");
				const auto inBase = [&project, &target](time::Ticks position)
				{
					return time::rebase(
						{time::TimeBase::Musical, position}, target.timeBase, project.tempo, project.sampleRate)
						.value;
				};
				const auto part = model
									  .runEdit("midiPart.add", project,
										  {{"track", targetId}, {"position", inBase(at)},
											  {"length", inBase(at + tick(slices)) - inBase(at)}},
										  context)
									  .at("part")
									  .at("id")
									  .get<ObjectId>();
				Json notes = Json::array();
				for (int slice = 0; slice < slices && root + slice < 128; ++slice)
				{
					const int64_t length = tick(slice + 1) - tick(slice);
					// A manual marker may lie so close to another that the slice is shorter than a tick: no note.
					if (length > 0)
						notes.push_back({{"position", tick(slice)}, {"length", length}, {"pitch", root + slice},
							{"velocity", 1.0}});
				}
				if (!notes.empty())
					model.runEdit("note.add", project, {{"part", part}, {"notes", std::move(notes)}}, context);
				return Json{{"part", toJson(project.midiParts.at(part))}};
			});

		const Json numbers = {{"type", "array"}, {"items", number}};
		model.addEdit(engine,
			{"sampler.zeroCrossings", 1,
				"Where Snap to Zero Crossing (reference manual p. 713) moves positions of a sampler track's sample, "
				"shares of it as Start, End and the loop's start and end are, counted from its end while Reverse is "
				"on: each to the nearest frame within 50 ms where the sum of the sample's channels changes sign (of "
				"the two frames there, the one nearer to zero), within the sample that Trim Sample leaves. A position "
				"without a zero crossing near stays. Refused for a sampler without a sample. Returns positions in the "
				"same order.",
				objectSchema({{"track", integer}, {"positions", numbers}}, {"track", "positions"}),
				objectSchema({{"positions", numbers}}, {"positions"}), true},
			{},
			[](Project& project, CommandContext& context)
			{
				const Json& parameters = context.parameters();
				const Channel& channel = samplerChannel(project, parameters.at("track").get<ObjectId>());
				require(channel.sample != 0, "the sampler has no sample");
				const MediaFile& media = project.media.at(project.clips.at(channel.sample).media);
				const bool reverse = parameter(channel, Sampler::Reverse, 0.0) >= 0.5;
				const processors::TrimmedFrames trim = trimmed(channel, media.length);
				require(trim.frames > 0, "the sampler's sample is empty");
				const auto frames = static_cast<double>(trim.frames);
				Json positions = Json::array();
				for (const Json& position : parameters.at("positions"))
				{
					const double share = std::clamp(position.get<double>(), 0.0, 1.0);
					const auto frame = trim.from + std::llround((reverse ? 1.0 - share : share) * frames);
					const time::Samples found = zeroCrossingFrame(media, frame, trim.from, trim.from + trim.frames - 1);
					const double snapped = static_cast<double>(found - trim.from) / frames;
					if (found == frame)
						positions.push_back(share);
					else
						positions.push_back(reverse ? 1.0 - snapped : snapped);
				}
				return Json{{"positions", std::move(positions)}};
			});
	}
}
