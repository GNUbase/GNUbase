// SPDX-License-Identifier: GPL-3.0-or-later
// Channel configurations and multichannel tracks (#169, reference manual pp. 208-212): switching a channel between
// mono and stereo, splitting multichannel tracks into mono tracks and merging mono tracks into multichannel ones. The
// split and merged files are written on the command thread, as audioFile.import splits files; each command is one undo
// step made of the commands a client would send, and the files it wrote stay for redo.
#include "engine/document/multichannel.h"

#include "engine/audio/fades.h"
#include "engine/audiofile/audiofile.h"
#include "engine/audiofile/resampler.h"
#include "engine/document/channelformat.h"
#include "engine/document/chordtrack.h"
#include "engine/document/document.h"
#include "engine/document/pitchsegments.h"
#include "engine/document/projectmodel.h"
#include "engine/document/serialize.h"
#include "engine/document/warp.h"
#include "engine/engine.h"
#include "engine/media/backup.h"
#include "engine/time/tempomap.h"

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <exception>
#include <filesystem>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

namespace gnubase::engine
{
	namespace
	{
		namespace fs = std::filesystem;

		void require(bool condition, const std::string& message)
		{
			if (!condition)
				throw CommandError(message);
		}

		ChannelFormat formatOf(const Project& project, const Track& track)
		{
			return track.channel == 0 ? ChannelFormat::None : project.channels.at(track.channel).format;
		}

		// The child busses of a bus or channel, by the parent channel each of their channels is (reference manual
		// p. 210): where a split track's mono tracks go when it is routed to one with child busses.
		std::map<int, ObjectId> childBussesOf(const Project& project, ObjectId destination)
		{
			std::map<int, ObjectId> children;
			if (destination == 0)
				return children;
			for (const Bus& bus : project.busses)
				if (bus.parent == destination)
					for (const int channel : bus.parentChannels)
						children.try_emplace(channel, bus.id);
			return children;
		}

		// The output bus that a group of mono tracks all play separate channels of, through child busses of it
		// (reference manual p. 212): 0 when they aren't.
		ObjectId sharedOutput(const Project& project, const std::vector<ObjectId>& group)
		{
			ObjectId parentId = 0;
			std::set<int> taken; // the parent channels the group's tracks use
			for (const ObjectId id : group)
			{
				const ObjectId output = project.channels.at(project.trackById.at(id).channel).output;
				const auto child = std::find_if(project.busses.begin(), project.busses.end(),
					[output](const Bus& bus) { return bus.id == output; });
				if (child == project.busses.end() || child->direction != BusDirection::Output || child->parent == 0 ||
					child->parentChannels.empty())
					return 0; // not routed to a child bus
				if (parentId == 0)
					parentId = child->parent;
				else if (parentId != child->parent)
					return 0; // not all on children of one bus
				for (const int channel : child->parentChannels)
					if (!taken.insert(channel).second)
						return 0; // two of the tracks on one channel
			}
			if (parentId == 0)
				return 0;
			const auto parent = std::find_if(project.busses.begin(), project.busses.end(),
				[parentId](const Bus& bus) { return bus.id == parentId; });
			if (parent == project.busses.end() || parent->parent != 0 || parent->direction != BusDirection::Output)
				return 0; // the parent must be a top-level output bus
			return parentId;
		}

		// The audio tracks the command works on, from top to bottom: the parameters' tracks, or without them every
		// mono (mono) or multichannel audio track that isn't frozen.
		std::vector<ObjectId> sourceTracks(const Project& project, const Json& parameters, bool mono)
		{
			const auto fits = [&project, mono](const Track& track)
			{
				const int channels = channelCount(formatOf(project, track));
				return track.type == TrackType::Audio && (mono ? channels == 1 : channels > 1);
			};
			const char* kind = mono ? "mono" : "multichannel";
			std::set<ObjectId> given;
			for (const Json& item : parameters.value("tracks", Json::array()))
			{
				const auto found = project.trackById.find(item.get<ObjectId>());
				require(found != project.trackById.end(), "no track " + item.dump());
				require(fits(found->second), found->second.name + " isn't a " + kind + " audio track");
				require(!found->second.frozen, found->second.name + " is frozen");
				given.insert(found->first);
			}
			std::vector<ObjectId> tracks;
			for (const ObjectId id : project.trackOrder())
			{
				const Track& track = project.trackById.at(id);
				if (parameters.contains("tracks") ? given.count(id) != 0 : fits(track) && !track.frozen)
					tracks.push_back(id);
			}
			require(!tracks.empty(), std::string("there is no ") + kind + " audio track");
			return tracks;
		}

		// The folder in the project's media folder that the command writes its files into.
		fs::path writeFolder(const ProjectModel& model, const char* name)
		{
			require(!model.mediaFolder().empty(), "save the project first: the files go into its project folder");
			const fs::path folder = model.mediaFolder() / name;
			std::error_code error;
			fs::create_directories(folder, error);
			require(!error, "can't create " + folder.u8string() + ": " + error.message());
			return folder;
		}

		// Keep Source Tracks, Mute Source Tracks or Delete Source Tracks, once the new tracks are in.
		void treatSource(ProjectModel& model, Project& project, ObjectId track, CommandContext& context)
		{
			const std::string source = context.parameters().value("source", std::string("keep"));
			if (source == "newProject")
				return; // Create New Project: the sources go with the project the command opens at the end
			if (source == "mute")
				model.runEdit("channel.set", project,
					{{"channel", project.trackById.at(track).channel}, {"mute", true}}, context);
			else if (source == "delete")
				model.runEdit("track.remove", project, {{"track", track}}, context);
		}

		// A copy of a track right below it, with its channel settings and events, as the given format, panned to pan,
		// routed to output when it isn't 0. Its audio parts are its own, not shared copies of the track's, as their
		// events change on their own.
		ObjectId copyAs(ProjectModel& model, Project& project, ObjectId track, const std::string& name,
			ChannelFormat format, double pan, ObjectId output, CommandContext& context)
		{
			const auto copy = model.runEdit("track.duplicate", project, {{"track", track}}, context)
								  .at("track")
								  .at("id")
								  .get<ObjectId>();
			for (auto& [id, part] : project.audioParts)
				if (part.track == copy && part.shared != 0)
				{
					part.shared = 0; // the source's last copy leaves its group when the next edit syncs it
					context.emit("audioPart.changed", {{"part", toJson(part)}});
				}
			model.runEdit("track.set", project, {{"track", copy}, {"name", name}}, context);
			Json parameters = {
				{"channel", project.trackById.at(copy).channel}, {"format", formatName(format)}, {"pan", pan}};
			if (format != ChannelFormat::Stereo)
			{
				parameters["panner"] = "balance"; // the combined panner is a stereo channel's
				// The copies are panned to their sides (p. 210), which the converter would put in the middle: they
				// keep the panner the routing gives them (pp. 831-833).
				parameters["channelPanner"] = "panner";
			}
			if (output != 0)
				parameters["output"] = output;
			model.runEdit("channel.set", project, parameters, context);
			return copy;
		}

		// Create New Project (reference manual pp. 210, 212): opens a new project, without a file, that contains
		// only the resulting tracks and the folders they are in; every other track goes, with the clips and media
		// files only they used. The files the command wrote stay where they are, and the new project refers to them
		// until it is saved. The command records no undo step: the new project's history starts empty.
		void openNewProject(ProjectModel& model, Project& project, const Json& added, CommandContext& context)
		{
			std::set<ObjectId> keep; // the resulting tracks, and the folders above them
			for (const Json& id : added)
			{
				ObjectId track = id.get<ObjectId>();
				while (track != 0 && keep.insert(track).second)
					track = project.trackById.at(track).parent;
			}
			std::vector<ObjectId> all;
			all.reserve(project.trackById.size());
			for (const auto& [id, track] : project.trackById)
				all.push_back(id);
			for (const ObjectId id : all)
				if (keep.count(id) == 0 && project.trackById.find(id) != project.trackById.end())
					model.runEdit("track.remove", project, {{"track", id}}, context); // a folder takes its subtree
			model.runEdit("pool.removeUnused", project, Json::object(), context);
			model.openUnsaved(project, context);
			context.markProjectOpened();
		}

		// Writes a mono file of each channel of a media file into folder and adds them to the project. Their names
		// are the file's stem, the separator of nameFormat and the channel's name (take-L.wav).
		std::vector<ObjectId> splitFile(ProjectModel& model, Project& project, const MediaFile& media,
			const fs::path& folder, const std::string& separator, std::vector<std::string>& written,
			CommandContext& context)
		{
			std::set<std::string> taken = takenNames(folder);
			const std::string stem = fs::u8path(media.path).stem().u8string();
			std::vector<std::string> outputs;
			try
			{
				for (int c = 0; c < media.channels; ++c)
				{
					const auto name = fs::u8path(stem + separator + splitChannelName(media.channels, c) + ".wav");
					outputs.push_back(createFreeFile(folder, name, taken).u8string());
					written.push_back(outputs.back());
				}
				convertSampleRate(media.path, outputs, media.sampleRate);
			}
			catch (const std::exception& problem)
			{
				throw CommandError(problem.what());
			}
			std::vector<ObjectId> mono;
			mono.reserve(outputs.size());
			for (const std::string& path : outputs)
				mono.push_back(model.runEdit("media.add", project, {{"path", path}}, context)
						.at("media")
						.at("id")
						.get<ObjectId>());
			return mono;
		}

		Json splitToMono(ProjectModel& model, Project& project, CommandContext& context)
		{
			const std::vector<ObjectId> tracks = sourceTracks(project, context.parameters(), false);
			const std::string separator = splitSeparator(context.parameters().value("nameFormat", std::string("dash")));
			const fs::path folder = writeFolder(model, "Split");
			std::map<ObjectId, std::vector<ObjectId>> splitMedia;    // a media file's mono files
			std::map<std::pair<ObjectId, int>, ObjectId> splitClips; // a clip's per channel
			std::vector<std::string> written;
			Json added = Json::array();
			try
			{
				for (const ObjectId id : tracks)
				{
					const Track source = project.trackById.at(id);
					const ChannelFormat format = formatOf(project, source);
					const int count = channelCount(format);
					// A track routed to an output bus, group or effect channel with child busses has its mono
					// tracks routed to their channels (reference manual p. 210).
					const std::map<int, ObjectId> children =
						childBussesOf(project, project.channels.at(source.channel).output);
					std::vector<ObjectId> copies(static_cast<size_t>(count));
					// Each copy goes right below the source track, the last channel's first.
					for (int c = count - 1; c >= 0; --c)
					{
						const std::string speaker = speakerName(speakers(format).at(static_cast<size_t>(c)));
						const auto child = children.find(c);
						ObjectId route = 0;
						double pan = 0.0;
						if (child != children.end())
						{
							const auto bus = std::find_if(project.busses.begin(), project.busses.end(),
								[id = child->second](const Bus& b) { return b.id == id; });
							if (bus != project.busses.end())
							{
								const int channels = channelCount(bus->format);
								if (channels == 1)
								{
									route = bus->id; // a mono child bus: panned to the center
								}
								else if (channels == 2)
								{
									// A stereo child bus: the copy pans hard to its channel's side in it, left for
									// the child's first parent channel, right for its second (reference manual
									// p. 210).
									route = bus->id;
									const auto at =
										std::find(bus->parentChannels.begin(), bus->parentChannels.end(), c);
									pan = at == bus->parentChannels.begin() ? -1.0 : 1.0;
								}
								// A child bus with more channels: the copy stays unrouted.
							}
						}
						// Routed to its child bus, or else panned: a split stereo track's mono tracks hard left
						// and right (reference manual p. 210), the others to the center.
						if (route == 0 && format == ChannelFormat::Stereo)
							pan = c == 0 ? -1.0 : 1.0;
						// The new track's name: the source's, the separator of nameFormat and the speaker.
						std::string copyName = source.name;
						copyName += separator;
						copyName += speaker;
						const ObjectId copy =
							copyAs(model, project, id, copyName, ChannelFormat::Mono, pan, route, context);
						copies[static_cast<size_t>(c)] = copy;
						std::vector<ObjectId> gone;
						for (auto& [eventId, event] : project.audioEvents)
						{
							if (event.track != copy)
								continue;
							const Clip clip = project.clips.at(event.clip);
							const MediaFile media = project.media.at(clip.media);
							// A mono file plays on the first two tracks as it is; a file with fewer channels than the
							// track has none for the others.
							if (media.channels == 1 ? c >= 2 : c >= media.channels)
								gone.push_back(eventId);
							if (media.channels == 1 || c >= media.channels)
								continue;
							auto& mono = splitMedia[media.id];
							if (mono.empty())
								mono = splitFile(model, project, media, folder, separator, written, context);
							ObjectId& split = splitClips[{clip.id, c}];
							if (split == 0)
							{
								Clip copied = clip;
								copied.id = project.newId();
								copied.media = mono.at(static_cast<size_t>(c));
								// The split file holds the processed audio already.
								copied.processes.clear();
								copied.sourceMedia = 0;
								copied.name = clip.name + " " + splitChannelName(media.channels, c);
								project.clips[copied.id] = copied;
								context.emit("clip.added", {{"clip", toJson(project, copied)}});
								split = copied.id;
							}
							event.clip = split;
							context.emit("audioEvent.changed", {{"event", toJson(event)}});
						}
						for (const ObjectId event : gone)
							model.runEdit("audioEvent.remove", project, {{"event", event}}, context);
					}
					for (const ObjectId copy : copies)
						added.push_back(copy);
					treatSource(model, project, id, context);
				}
				if (context.parameters().value("source", std::string("keep")) == "newProject")
					openNewProject(model, project, added, context);
			}
			catch (...)
			{
				removeFiles(written);
				throw;
			}
			return {{"tracks", std::move(added)}};
		}

		// The name of the track that tracks merge into, from the topmost one's (reference manual p. 211): without the
		// first channel's suffix, such as "_L" or "(L)", or else with the format added.
		std::string mergedName(const std::string& name, ChannelFormat format)
		{
			const std::string speaker = speakerName(speakers(format).front());
			for (const std::string& suffix : {"(" + speaker + ")", speaker})
			{
				if (name.size() <= suffix.size() ||
					name.compare(name.size() - suffix.size(), suffix.size(), suffix) != 0)
					continue;
				std::string stem = name.substr(0, name.size() - suffix.size());
				if (suffix == speaker && std::isalnum(static_cast<unsigned char>(stem.back())) != 0)
					continue; // part of a word, such as the L of "Vocal"
				while (!stem.empty() && std::string(" _-.").find(stem.back()) != std::string::npos)
					stem.pop_back();
				if (!stem.empty())
					return stem;
			}
			return name + " (" + formatName(format) + ")";
		}

		// An event's volume envelope at a frame of the event: its volume, volume curve and fades, as playback applies
		// them (rendersnapshot.cpp, playback.cpp).
		double envelopeAt(const AudioEvent& event, const std::vector<GainPoint>& curve, time::Samples frame)
		{
			double gain = std::pow(10.0, event.volume / 20.0) * (event.invertPhase ? -1.0 : 1.0);
			gain *= curveGain(curve, static_cast<double>(event.offset + frame));
			if (event.fadeIn.length > 0 && frame < event.fadeIn.length)
				gain *=
					fadeGain(event.fadeIn.shape, static_cast<double>(frame) / static_cast<double>(event.fadeIn.length));
			if (event.fadeOut.length > 0 && frame + event.fadeOut.length > event.length)
				gain *= fadeGain(event.fadeOut.shape,
					static_cast<double>(event.length - frame) / static_cast<double>(event.fadeOut.length));
			return gain;
		}

		// A volume curve from the event's own offset on, shifted to start at 0: a point's position is in its
		// clip's frames, and the merged file starts at each event's offset, so the new event's curve is the lead's
		// from there on, cut to frames (the merged event's length) so that curves compare equal whatever the
		// events' own lengths are. cutVolumeCurve puts a point at the offset with the curve's value there and
		// drops the earlier points.
		std::vector<VolumePoint> curveFromOffset(const AudioEvent& event, time::Samples frames)
		{
			if (event.volumeCurve.empty())
				return {};
			std::vector<VolumePoint> part = cutVolumeCurve(event.volumeCurve, event.offset, event.offset + frames);
			for (VolumePoint& point : part)
				point.position -= event.offset;
			return part;
		}

		// Writes the events, one per channel (id 0 for none), into a file at path with a channel each, from their
		// offsets, as long as the longest of them. With bake, each channel's volume envelope (its volume, volume
		// curve and fades) is calculated into the file's samples (reference manual p. 211).
		void mergeFile(const Project& project, const std::vector<AudioEvent>& events, const fs::path& path,
			double sampleRate, bool bake)
		{
			std::vector<std::unique_ptr<AudioFileReader>> readers;
			std::vector<std::vector<GainPoint>> curves(events.size()); // each event's volume curve as it plays
			time::Samples frames = 0;
			for (size_t c = 0; c < events.size(); ++c)
			{
				readers.emplace_back();
				if (events[c].id == 0)
					continue;
				curves[c] = gainPoints(events[c].volumeCurve);
				const MediaFile& media = project.media.at(project.clips.at(events[c].clip).media);
				require(
					media.sampleRate == sampleRate, "the files of events at one position must have one sample rate");
				readers.back() = AudioFileReader::open(media.path);
				readers.back()->seek(events[c].offset);
				frames = std::max(frames, events[c].length);
			}
			WriteOptions options;
			options.sampleFormat = SampleFormat::Float32;
			options.sampleRate = sampleRate;
			options.channels = static_cast<int>(events.size());
			const auto writer = AudioFileWriter::create(path.u8string(), options);
			constexpr size_t block = 4096;
			std::vector<float> output;
			std::vector<float> input;
			for (time::Samples at = 0; at < frames; at += block)
			{
				const auto count = static_cast<size_t>(std::min<time::Samples>(block, frames - at));
				output.assign(count * events.size(), 0.0f);
				for (size_t c = 0; c < events.size(); ++c)
				{
					if (events[c].id == 0 || at >= events[c].length)
						continue;
					const auto channels = static_cast<size_t>(readers[c]->info().channels);
					const auto wanted =
						static_cast<size_t>(std::min(static_cast<time::Samples>(count), events[c].length - at));
					input.resize(wanted * channels);
					const size_t got = readers[c]->read(input.data(), wanted);
					for (size_t i = 0; i < got; ++i) // the first channel of a file with more
					{
						float sample = input[i * channels];
						if (bake)
							sample = static_cast<float>(
								sample * envelopeAt(events[c], curves[c], at + static_cast<time::Samples>(i)));
						output[(i * events.size()) + c] = sample;
					}
				}
				writer->write(output.data(), count);
			}
			writer->close();
		}

		Json mergeToMultiChannel(ProjectModel& model, Project& project, CommandContext& context)
		{
			const Json& parameters = context.parameters();
			const ChannelFormat format =
				formatFromName(parameters.value("format", std::string("stereo"))).value_or(ChannelFormat::None);
			require(channelCount(format) > 1, "format must be a multichannel format");
			const auto count = static_cast<size_t>(channelCount(format));
			const std::vector<ObjectId> tracks = sourceTracks(project, parameters, true);
			require(tracks.size() % count == 0,
				std::to_string(tracks.size()) + " tracks don't fill " + formatName(format) + " tracks evenly");
			const fs::path folder = writeFolder(model, "Merge");
			std::vector<std::string> written;
			Json added = Json::array();
			try
			{
				for (size_t first = 0; first < tracks.size(); first += count)
				{
					const std::vector<ObjectId> group(tracks.begin() + static_cast<std::ptrdiff_t>(first),
						tracks.begin() + static_cast<std::ptrdiff_t>(first + count));
					const Track top = project.trackById.at(group.front());
					// Events by their lane and position in samples, one per channel.
					std::map<std::pair<int, time::Samples>, std::vector<AudioEvent>> positions;
					for (size_t c = 0; c < count; ++c)
					{
						require(project.trackById.at(group[c]).parent == top.parent,
							"the tracks must be on the same level of the track list, in the same folder or none");
						for (const auto& [id, event] : project.audioEvents)
						{
							if (event.track != group[c])
								continue;
							require(event.part == 0, "the tracks' events must not be in audio parts");
							require(!warped(project.clips.at(event.clip)),
								"the tracks' events must not be warped: in musical mode or with warp markers");
							const Clip played = playedClip(
								project, event, ChordFollower(project, event.track), playedMap(project, event));
							require(!playsPitchEdits(played, event),
								"the tracks' events must not have pitch edits: flatten them first");
							auto& events = positions[{
								event.lane, time::toSamples(event.position, project.tempo, project.sampleRate)}];
							events.resize(count);
							events[c] = event;
						}
					}
					const std::string name = mergedName(top.name, format);
					const ObjectId copy = copyAs(model, project, group.front(), name, format, 0.0, 0, context);
					// Mono tracks routed to separate channels of one output bus give the merged track that bus
					// (reference manual p. 212).
					if (const ObjectId output = sharedOutput(project, group); output != 0)
						model.runEdit("channel.set", project,
							{{"channel", project.trackById.at(copy).channel}, {"output", output}}, context);
					for (const auto& [id, event] : std::map<ObjectId, AudioEvent>(project.audioEvents))
						if (event.track == copy)
							model.runEdit("audioEvent.remove", project, {{"event", id}}, context);
					// Below the source tracks.
					const std::vector<ObjectId>& list =
						top.parent == 0 ? project.tracks : project.trackById.at(top.parent).children;
					const auto below = std::find(list.begin(), list.end(), group.back()) - list.begin();
					model.runEdit(
						"track.move", project, {{"track", copy}, {"parent", top.parent}, {"index", below}}, context);
					std::set<std::string> taken = takenNames(folder);
					const fs::path fileName = fs::u8path(safeFileName(name) + ".wav");
					for (const auto& [place, events] : positions)
					{
						const AudioEvent& lead = *std::find_if(
							events.begin(), events.end(), [](const AudioEvent& event) { return event.id != 0; });
						// The merged event is as long as the longest of them.
						time::Samples longest = 0;
						for (const AudioEvent& event : events)
							if (event.id != 0)
								longest = std::max(longest, event.length);
						// Differing volume envelopes are calculated into the new file (reference manual p. 211);
						// with them all equal, the new event carries the topmost one's.
						const auto envelope = [longest](const AudioEvent& event)
						{
							return std::make_tuple(event.volume, event.invertPhase, curveFromOffset(event, longest),
								event.fadeIn, event.fadeOut);
						};
						const bool bake =
							std::any_of(events.begin(), events.end(), [&lead, &envelope](const AudioEvent& event)
								{ return event.id != 0 && envelope(event) != envelope(lead); });
						const double sampleRate = project.media.at(project.clips.at(lead.clip).media).sampleRate;
						const fs::path path = createFreeFile(folder, fileName, taken);
						written.push_back(path.u8string());
						mergeFile(project, events, path, sampleRate, bake);
						const Json media = model.runEdit("media.add", project, {{"path", path.u8string()}}, context);
						const Json clip = model.runEdit(
							"clip.add", project, {{"media", media.at("media").at("id")}, {"name", name}}, context);
						const time::Position at = time::rebase({time::TimeBase::Linear, place.second},
							project.trackById.at(copy).timeBase, project.tempo, project.sampleRate);
						const Json event = model.runEdit("audioEvent.add", project,
							{{"track", copy}, {"clip", clip.at("clip").at("id")}, {"position", at.value},
								{"volume", bake ? 0.0 : lead.volume}, {"mute", lead.mute}, {"lane", place.first}},
							context);
						if (!bake)
						{
							// Equal envelopes stay on the new event whole: its fades, and the volume curve and
							// phase they all share.
							if (lead.fadeIn.length > 0 || lead.fadeOut.length > 0)
								model.runEdit("audioEvent.setFades", project,
									{{"event", event.at("event").at("id")}, {"fadeIn", toJson(lead.fadeIn)},
										{"fadeOut", toJson(lead.fadeOut)}},
									context);
							if (lead.invertPhase)
								model.runEdit("event.set", project,
									{{"events", {event.at("event").at("id")}}, {"invertPhase", true}}, context);
							if (!lead.volumeCurve.empty())
								model.runEdit("audioEvent.setVolumeCurve", project,
									{{"event", event.at("event").at("id")},
										{"points", toJson(curveFromOffset(lead, longest))}},
									context);
						}
					}
					added.push_back(copy);
					for (const ObjectId id : group)
						treatSource(model, project, id, context);
				}
				if (context.parameters().value("source", std::string("keep")) == "newProject")
					openNewProject(model, project, added, context);
			}
			catch (const AudioFileError& problem)
			{
				removeFiles(written);
				throw CommandError(problem.what());
			}
			catch (...)
			{
				removeFiles(written);
				throw;
			}
			return {{"tracks", std::move(added)}};
		}
	}

	void registerMultiChannelCommands(ProjectModel& model, Engine& engine)
	{
		const Json id = {{"type", "integer"}};
		const Json tracks = {{"type", "array"}, {"items", id}, {"minItems", 1}};
		const Json source = {{"type", "string"}, {"enum", {"keep", "mute", "delete", "newProject"}}};
		const Json nameFormat = {{"type", "string"}, {"enum", {"dash", "underscore", "dot", "space"}}};
		const Json result = {{"type", "object"}, {"properties", {{"tracks", {{"type", "array"}, {"items", id}}}}},
			{"required", {"tracks"}}};
		const auto schema = [](Json properties, std::vector<std::string> required)
		{
			return Json{{"type", "object"}, {"properties", std::move(properties)}, {"required", std::move(required)},
				{"additionalProperties", false}};
		};
		const std::string options =
			" source is what happens to the source tracks: keep (default), mute or delete them, or newProject to "
			"open a new project that contains only the resulting tracks, without a file (the dialogs' Create New "
			"Project, reference manual pp. 210, 212); with newProject, the files stay where they were written and the "
			"new project refers to them until it is saved. The files go into a folder in the project's media folder, "
			"so the project must be saved; undo keeps them for redo. One undo step, none with newProject. Returns "
			"the new tracks from top to bottom.";

		model.addEdit(engine,
			{"channel.switchMonoStereo", 1,
				"Switches an audio, group or effect channel from mono to stereo or back (Channel Configuration, "
				"reference manual pp. 208-209), as channel.set with format does; not while recording, and not on a "
				"frozen track. Its input and output stay, and a stereo channel's combined panner becomes the balance. "
				"Returns the channel.",
				schema({{"channel", id}}, {"channel"}),
				{{"type", "object"}, {"properties", {{"channel", {{"type", "object"}}}}}, {"required", {"channel"}}},
				false},
			"Switch Channel Configuration",
			[&model](Project& project, CommandContext& context)
			{
				const auto channel = context.parameters().at("channel").get<ObjectId>();
				const auto found = project.channels.find(channel);
				require(found != project.channels.end(), "no channel " + std::to_string(channel));
				const Track& track = project.trackById.at(found->second.track);
				require(
					track.type == TrackType::Audio || track.type == TrackType::Group || track.type == TrackType::Effect,
					"only audio, group and effect channels switch between mono and stereo");
				const ChannelFormat format = found->second.format;
				require(format == ChannelFormat::Mono || format == ChannelFormat::Stereo,
					"only mono or stereo channels switch, not " + std::string(formatName(format)));
				require(!track.frozen, track.name + " is frozen: unfreeze it to switch its channel configuration");
				require(!context.call("transport.get").value("recording", false),
					"the channel configuration doesn't switch while recording");
				Json parameters = {{"channel", channel}, {"format", format == ChannelFormat::Mono ? "stereo" : "mono"}};
				if (format == ChannelFormat::Stereo)
					parameters["panner"] = "balance";
				return model.runEdit("channel.set", project, parameters, context);
			});
		model.addEdit(engine,
			{"track.splitToMono", 1,
				"Multi-Channel to Mono (reference manual pp. 209-211): puts each channel of multichannel audio tracks "
				"on a mono track of its own below it, named after it and the speaker with nameFormat between them "
				"(\"Guitar-L\" with the default dash). tracks are the "
				"tracks to split; without them, every multichannel audio track that isn't frozen. The new tracks are "
				"copies of the track with its channel settings, events and automation; a split stereo track's are "
				"panned hard left and right, the others' to the center. When the source track is routed to an output "
				"bus, a group or an effect channel with child busses, each new track is routed to its channel's child "
				"bus instead, panned to the center on a mono child bus and hard to its side on a stereo one; a child "
				"bus with more channels leaves it unrouted. Each event plays its channel of the file, "
				"written as a mono WAV file per channel into Split, named after the file and the channel with "
				"nameFormat between them as well: dash (take-L.wav, the default), underscore (take_L.wav), dot "
				"(take.L.wav) or space (take L.wav), as audioFile.import's. A mono file plays on the first two "
				"tracks as it is; a file with fewer channels than the track has no event on the other tracks." +
					options,
				schema({{"tracks", tracks}, {"nameFormat", nameFormat}, {"source", source}}, {}), result, false},
			"Split Multi-Channel to Mono",
			[&model](Project& project, CommandContext& context) { return splitToMono(model, project, context); });
		Json formats = {{"type", "string"}, {"enum", formatNames()}};
		model.addEdit(engine,
			{"track.mergeToMultiChannel", 1,
				"Mono to Multi-Channel (reference manual pp. 211-212): merges mono audio tracks into tracks of format "
				"(default stereo), each made of as many tracks as it has channels, in the order of the track list, "
				"below them. tracks are the tracks to merge; without them, every mono audio track that isn't frozen. "
				"They must fill the format evenly, each group on one level of the track list, with events outside "
				"audio parts, not warped (musical mode or warp markers) and without pitch edits "
				"(clip.detectPitch). A new track is a copy of the topmost track of its group with its channel settings "
				"and automation, its pan centered, named after it without "
				"the first channel's suffix (\"Vox_L\" or "
				"\"Vox (L)\" becomes \"Vox\"), or with the format added (\"Vox (stereo)\"). Events of the group at "
				"the same position on the same lane become one event of a WAV file in Merge with a channel each, as "
				"long as the longest, on that lane; its volume, mute, fades, volume curve and phase are the topmost "
				"event's. If the events "
				"at one position have differing volume envelopes (volume, volume curve, fades), these are calculated "
				"into the file and the new event plays at 0 dB without fades. If the group's tracks are routed to "
				"separate channels of one output bus through its child busses, the new track gets that bus as its "
				"output. Their files "
				"must have one sample rate." +
					options,
				schema({{"tracks", tracks}, {"format", formats}, {"source", source}}, {}), result, false},
			"Merge Mono to Multi-Channel", [&model](Project& project, CommandContext& context)
			{ return mergeToMultiChannel(model, project, context); });
	}
}
