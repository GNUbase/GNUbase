// SPDX-License-Identifier: GPL-3.0-or-later
// OMF import and export (#202): omfFile.tracks lists an OMF file's tracks for the import options, omfFile.import puts
// the clips of its audio tracks on new audio tracks, omfFile.export writes audio tracks into an OMF file. Files are
// read and written on the command thread, like audioFile.import's; the import is one undo step that adds media, clips,
// tracks and events through the same commands a client would send. The import itself works on the exchange file model
// (omf::File) that the AAF reader fills too, and the export collects its content (omf::Export) for both kinds of files,
// so aafFile.import and aafFile.export share them (#201).
#include "engine/document/omfcommands.h"

#include "engine/audio/fades.h"
#include "engine/audiofile/audiofile.h"
#include "engine/audiofile/resampler.h"
#include "engine/document/channelformat.h"
#include "engine/document/chordtrack.h"
#include "engine/document/document.h"
#include "engine/document/projectmodel.h"
#include "engine/document/serialize.h"
#include "engine/engine.h"
#include "engine/media/backup.h"
#include "engine/omf/exchangeexport.h"
#include "engine/omf/omf.h"
#include "engine/omf/omfwriter.h"
#include "engine/time/tempomap.h"
#include "engine/time/timecode.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <ctime>
#include <exception>
#include <fstream>
#include <iterator>
#include <limits>
#include <map>
#include <optional>
#include <random>
#include <set>
#include <stdexcept>
#include <string>
#include <tuple>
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

		omf::File readFile(const std::string& path)
		{
			try
			{
				return omf::read(fs::u8path(path));
			}
			catch (const omf::Error& error)
			{
				throw CommandError(error.what());
			}
		}

		// The last part of a path written on any system: after the last slash, backslash or colon (old macOS).
		std::string fileNameOf(const std::string& path)
		{
			const size_t slash = path.find_last_of("/\\:");
			return slash == std::string::npos ? path : path.substr(slash + 1);
		}

		// Where a media file that isn't embedded is: where the exchange file says, or else next to it or in the
		// folder "<its name> Media" next to it, where the export's Copy Media puts them, by the name of its path or of
		// the media.
		std::string locate(const omf::Media& media, const fs::path& file)
		{
			std::vector<fs::path> candidates;
			candidates.reserve((media.paths.size() * 3) + 2);
			for (const std::string& path : media.paths)
				candidates.push_back(fs::u8path(path));
			const fs::path folder = file.parent_path();
			for (const fs::path& each : {folder, folder / fs::u8path(file.stem().u8string() + " Media")})
			{
				for (const std::string& path : media.paths)
					candidates.push_back(each / fs::u8path(fileNameOf(path)));
				if (!media.name.empty())
					candidates.push_back(each / fs::u8path(fileNameOf(media.name)));
			}
			std::error_code error;
			for (const fs::path& candidate : candidates)
				if (fs::is_regular_file(candidate, error))
					return candidate.u8string();
			std::string paths;
			for (const std::string& path : media.paths)
				paths += " " + path;
			throw CommandError("can't find the media file " + media.name + (paths.empty() ? "" : ":" + paths) +
				" (nor next to the file)");
		}

		int64_t frames(double seconds, double sampleRate)
		{
			return std::llround(seconds * sampleRate);
		}

		// Where a time of a composition, in seconds from its start, has its timecode in a project with projectRate: the
		// same hours, minutes and seconds, and the frames as the same part of a second. In seconds from timecode zero.
		double timecodeSeconds(const omf::StartTimecode& start, double seconds, time::FrameRate projectRate)
		{
			const time::FrameRate rate{start.fps, start.pullDown, start.drop};
			const double frame =
				static_cast<double>(start.frame) + (seconds * start.fps / (start.pullDown ? 1.001 : 1.0));
			const auto whole = static_cast<int64_t>(std::floor(frame + 1e-6));
			time::Timecode label = time::fromFrameNumber(whole, rate);
			double rest = (label.frames + (frame - static_cast<double>(whole))) / start.fps;
			label.frames = 0;
			// Drop-frame rates skip a fifteenth of a second of labels at the start of each minute but every tenth:
			// those times go to the first label there is.
			if (projectRate.dropFrame && label.seconds == 0 && label.minutes % 10 != 0)
				rest = std::max(rest, 1.0 / 15.0);
			return time::toSeconds(label, projectRate) + (rest * (projectRate.pullDown ? 1.001 : 1.0));
		}

		double decibels(double gain, double most)
		{
			return gain <= 0.0 ? g_minEventVolume : std::clamp(20.0 * std::log10(gain), g_minEventVolume, most);
		}

		// The volume automation that plays the clips of a track with their gain, as automationPoint.add's points.
		// at gives the sample of a time, most is the highest volume.
		Json gainAutomation(const std::vector<omf::Clip>& clips, const std::function<int64_t(double)>& at, double most)
		{
			Json points = Json::array();
			if (std::all_of(clips.begin(), clips.end(), [](const omf::Clip& clip) { return clip.gain.empty(); }))
				return points;
			for (size_t i = 0; i < clips.size(); ++i)
			{
				const std::vector<omf::GainPoint> gain =
					clips[i].gain.empty() ? std::vector<omf::GainPoint>{{clips[i].position, 1.0}} : clips[i].gain;
				// Up to the next clip, which may overlap this one's end in a transition.
				const double end = i + 1 < clips.size() ? clips[i + 1].position : std::numeric_limits<double>::max();
				for (size_t p = 0; p < gain.size() && gain[p].time <= end; ++p)
				{
					const bool last = p + 1 == gain.size() || gain[p + 1].time > end;
					// The line to a point after the next clip's start goes on up to there.
					const bool cut = last && p + 1 < gain.size() && gain[p].time < end;
					points.push_back({{"position", at(gain[p].time)}, {"value", decibels(gain[p].gain, most)},
						{"shape", last && !cut ? "step" : "linear"}});
					if (cut)
					{
						const double part = (end - gain[p].time) / (gain[p + 1].time - gain[p].time);
						const double there = gain[p].gain + ((gain[p + 1].gain - gain[p].gain) * part);
						points.push_back({{"position", at(end)}, {"value", decibels(there, most)}, {"shape", "step"}});
					}
				}
			}
			return points;
		}

		// The crossfade of a transition from out into in, as crossfade.set takes it: each clip's fade at the overlap,
		// in the event's frames (fadeOut, fadeIn), or a mix of its own.
		Json crossfadeOf(const omf::Clip& out, const omf::Clip& in, int64_t fadeOut, int64_t fadeIn)
		{
			if (in.dissolve)
				return {{"mode", "equalGain"}, {"shape", "linear"}};
			if (fadeOut == 0 && fadeIn == 0)
				return {{"mode", "equalPower"}};
			Json crossfade = {{"length", std::max<int64_t>(fadeIn, 1)}, {"outLength", std::max<int64_t>(fadeOut, 1)}};
			if (out.fadeOutPower != in.fadeInPower)
			{
				crossfade["mode"] = "custom";
				crossfade["shape"] = in.fadeInPower ? "equalPower" : "linear";
				crossfade["outShape"] = out.fadeOutPower ? "equalPower" : "linear";
				return crossfade;
			}
			crossfade["mode"] = in.fadeInPower ? "equalPower" : "equalGain";
			return crossfade;
		}

		// A tempo map moved later by ticks: the first tempo holds over the time prepended before it, and a ramp from
		// the first event starts at a new point there so that it keeps its length and shape.
		std::vector<time::TempoPoint> shiftedTempo(const time::TempoMap& map, time::Ticks ticks)
		{
			const std::vector<time::TempoPoint>& points = map.points();
			if (points.size() < 2 || ticks <= 0)
				return points;
			std::vector<time::TempoPoint> moved;
			moved.reserve(points.size() + 1);
			moved.push_back(points.front());
			if (points[1].ramp)
				moved.push_back({ticks, points.front().bpm, true});
			for (size_t index = 1; index < points.size(); ++index)
				moved.push_back({points[index].position + ticks, points[index].bpm, points[index].ramp});
			return moved;
		}

		time::Ticks tempoTicks(const time::TempoMap& map, double seconds)
		{
			return static_cast<time::Ticks>(
				std::llround(seconds * map.points().front().bpm * time::g_ticksPerQuarter / 60.0));
		}

		// Moves everything already on the project's timeline later by seconds, as when the project's start moves back
		// to an imported file's timecode: linear positions by the samples, musical ones by the ticks, and the tempo,
		// signature, arranger, transpose and chord tracks with them. Announce the changed objects; the caller
		// changes the project setup and moves the transport.
		void shiftTimeline(Project& project, double seconds, CommandContext& context)
		{
			const time::Samples samples = frames(seconds, project.sampleRate);
			const time::Ticks ticks = tempoTicks(project.tempo, seconds);
			const auto moved = [&](time::Position& position)
			{ position.value += position.base == time::TimeBase::Musical ? ticks : samples; };
			forEveryEventAndPart(
				project,
				[&](AudioEvent& event, bool plays)
				{
					// Where it was before quantizing and before slicing moves with it, so resetting puts it back.
					if (event.quantizeOrigin)
					{
						moved(event.quantizeOrigin->original.position);
						moved(event.quantizeOrigin->quantized.position);
					}
					if (event.sliceOrigin)
						moved(event.sliceOrigin->timing.position);
					moved(event.position);
					if (plays)
						context.emit("audioEvent.changed", {{"event", toJson(event)}});
				},
				[&](AudioPart& part, bool plays)
				{
					moved(part.position);
					if (plays)
						context.emit("audioPart.changed", {{"part", toJson(part)}});
				},
				[&](MidiPart& part, bool plays)
				{
					moved(part.position);
					if (plays)
						context.emit("midiPart.changed", {{"part", toJson(part)}});
				});
			for (auto& [id, lane] : project.automation)
			{
				for (auto* points : {&lane.points, &lane.trim})
					for (auto& [pointId, point] : *points)
						moved(point.position);
				if (!lane.points.empty() || !lane.trim.empty())
					context.emit("automationLane.changed", {{"lane", toJson(lane)}});
			}
			for (auto& [id, marker] : project.markers)
			{
				moved(marker.position);
				moved(marker.end);
				context.emit("marker.changed", {{"marker", toJson(marker)}});
			}
			for (auto& [id, event] : project.videoEvents)
			{
				moved(event.position);
				moved(event.end);
				context.emit("videoEvent.changed", {{"event", toJson(event)}});
			}
			if (!project.arranger.events.empty())
			{
				for (ArrangerEvent& event : project.arranger.events)
				{
					moved(event.position);
					moved(event.end);
				}
				context.emit("arranger.changed", arrangerJson(project));
			}
			if (!project.transpose.events.empty())
			{
				for (TransposeEvent& event : project.transpose.events)
					moved(event.position);
				context.emit("transpose.changed", transposeJson(project));
			}
			bool chordsMoved = false;
			for (std::vector<ChordEvent>* events : {&project.chords.events, &project.chords.scales})
				for (ChordEvent& event : *events)
				{
					moved(event.position);
					chordsMoved = true;
				}
			for (auto& [track, follow] : project.chords.follow)
				for (ChordSource& source : follow.source)
				{
					source.position += ticks;
					chordsMoved = true;
				}
			if (chordsMoved)
				context.emit("chord.changed", chordJson(project));
			bool tempoMoved = false;
			const time::TempoMap shifted(shiftedTempo(project.tempo, ticks));
			if (shifted != project.tempo)
			{
				project.tempo = shifted;
				tempoMoved = true;
			}
			const time::TempoMap otherShifted(shiftedTempo(project.otherTempo, ticks));
			if (otherShifted != project.otherTempo)
			{
				project.otherTempo = otherShifted;
				tempoMoved = true;
			}
			if (tempoMoved)
				context.emit("tempo.changed", tempoJson(project));
			if (ticks > 0)
			{
				std::vector<time::SignatureChange> changes = project.signatures.changes();
				const time::Ticks bar = project.signatures.barStart(1);
				const int64_t bars = bar > 0
					? static_cast<int64_t>(std::llround(static_cast<double>(ticks) / static_cast<double>(bar)))
					: 0;
				bool signaturesMoved = false;
				if (bars != 0)
					for (time::SignatureChange& change : changes)
						if (change.bar != 0)
						{
							change.bar += bars;
							signaturesMoved = true;
						}
				if (signaturesMoved)
				{
					project.signatures = time::SignatureMap(changes);
					context.emit("signature.changed", signaturesJson(project));
				}
			}
		}

		// Imports an exchange file (OMF #202, AAF #201) into the project: its audio tracks become new linear audio
		// tracks with an event per clip. exchange is the file's model with a way to write its embedded media.
		Json importFile(ProjectModel& model, Project& project, CommandContext& context, const fs::path& mediaFolder,
			const ExchangeFile& exchange)
		{
			const Json& parameters = context.parameters();
			const std::string path = parameters.at("file").get<std::string>();
			const omf::File& file = exchange.model;
			const auto position = parameters.value("position", int64_t{0});
			require(position >= 0, "position must not be negative");
			const std::string placement = parameters.value("placement", "position");
			require(placement == "position" || !parameters.contains("position"),
				"position is only for placement position: the file's timecode says where the others are");
			const bool automation = parameters.value("clipGainAsAutomation", false);
			std::vector<size_t> chosen;
			if (parameters.contains("tracks"))
				chosen = parameters.at("tracks").get<std::vector<size_t>>();
			else
				for (size_t i = 0; i < file.tracks.size(); ++i)
					if (file.tracks[i].kind == "audio")
						chosen.push_back(i);
			for (const size_t index : chosen)
			{
				require(index < file.tracks.size(), "the file has no track " + std::to_string(index));
				require(file.tracks[index].kind == "audio",
					"track " + std::to_string(index) + " is a " + file.tracks[index].kind +
						" track: only audio tracks are imported");
			}
			const auto run = [&model, &project, &context](const char* command, const Json& commandParameters)
			{ return model.runEdit(command, project, commandParameters, context); };
			const time::TempoMap tempoBefore = project.tempo;
			// AAF import at a timecode before the project's start (reference manual p. 1545): the project's start
			// moves back to the earliest imported timecode, and everything on the timeline moves later by that time,
			// in the import's undo step.
			time::Samples shiftSamples = 0;
			time::Ticks tickShift = 0;
			if (exchange.movesProjectStart && placement != "position")
			{
				std::optional<double> earliest;
				const auto consider = [&](const omf::Track& track, const omf::Clip& clip)
				{
					if (!track.start)
						return;
					const double at = placement == "timecode"
						? timecodeSeconds(*track.start, clip.position, project.setup.frameRate)
						: timecodeSeconds(*track.start, 0.0, project.setup.frameRate) + clip.position;
					earliest = earliest ? std::min(*earliest, at) : at;
				};
				for (const size_t index : chosen)
					for (const omf::Clip& clip : file.tracks[index].clips)
						if (clip.length > 0.0)
							consider(file.tracks[index], clip);
				if (parameters.value("videoMarkers", false))
					for (const omf::Track& track : file.tracks)
						if (track.kind == "video")
							for (const omf::Clip& clip : track.clips)
								consider(track, clip);
				if (earliest && frames(*earliest - project.setup.startTime, project.sampleRate) < 0)
				{
					require(*earliest >= 0.0, "the file's timecode lies before 00:00:00:00");
					const Json transport = context.call("transport.get");
					require(!transport.at("recording").get<bool>() && !transport.at("countingIn").get<bool>(),
						"stop recording first");
					for (const auto& entry : project.trackById)
						require(!entry.second.frozen,
							entry.second.name + " is frozen: unfreeze it to move the project's start");
					const double shift = project.setup.startTime - *earliest;
					tickShift = tempoTicks(tempoBefore, shift);
					shiftTimeline(project, shift, context);
					shiftSamples = frames(shift, project.sampleRate);
					run("project.set",
						{{"startTime", *earliest},
							{"length", std::min(project.setup.length + shift, g_maxProjectLength)}});
				}
			}
			// The sample of a time on a track, in seconds from its composition's start. A composition without a
			// timecode starts at the project's start.
			const auto sampleAt = [&](const omf::Track& track, double seconds)
			{
				if (placement == "position" || !track.start)
					return position + frames(seconds, project.sampleRate);
				const time::FrameRate rate = project.setup.frameRate;
				const double at = placement == "timecode" ? timecodeSeconds(*track.start, seconds, rate)
														  : timecodeSeconds(*track.start, 0.0, rate) + seconds;
				const int64_t sample = frames(at - project.setup.startTime, project.sampleRate);
				require(sample >= 0,
					"the file's timecode lies before the project's start: import it at a position or set the "
					"project's start time to it first");
				return sample;
			};
			Json tracks = Json::array();
			Json mediaIds = Json::array();
			Json events = Json::array();
			Json markers = Json::array();
			int64_t end = 0;                  // of the last event, in samples
			std::vector<std::string> written; // the embedded media files, removed if the import fails
			try
			{
				std::map<size_t, Json> added; // by omf::File::media: the media file's media.add result and clip
				std::set<std::string> taken;
				const auto mediaFor = [&](size_t index) -> const Json&
				{
					if (const auto known = added.find(index); known != added.end())
						return known->second;
					const omf::Media& media = file.media.at(index);
					std::string mediaPath;
					if (!media.hasEmbedded())
					{
						mediaPath = locate(media, fs::u8path(path));
					}
					else
					{
						require(!mediaFolder.empty(),
							"there is no folder to write the media files of " + path + " into: save the project first");
						std::error_code error;
						fs::create_directories(mediaFolder, error);
						require(!error, "can't create " + mediaFolder.u8string() + ": " + error.message());
						if (taken.empty())
							taken = takenNames(mediaFolder);
						const std::string stem = media.name.empty() ? fs::u8path(path).stem().u8string() : media.name;
						try
						{
							mediaPath =
								createFreeFile(mediaFolder, fs::u8path(fileNameOf(stem) + media.extension), taken)
									.u8string();
							written.push_back(mediaPath);
							exchange.copyEmbedded(media, fs::u8path(mediaPath));
							noteWrittenFile(fs::u8path(mediaPath));
						}
						catch (const std::exception& problem)
						{
							throw CommandError(problem.what());
						}
					}
					Json result = run("media.add", {{"path", mediaPath}}).at("media");
					mediaIds.push_back(result.at("id"));
					Json clipParameters = {{"media", result.at("id")}};
					if (!media.name.empty())
						clipParameters["name"] = media.name;
					result["clip"] = run("clip.add", clipParameters).at("clip").at("id");
					return added.emplace(index, std::move(result)).first->second;
				};

				for (const size_t index : chosen)
				{
					const omf::Track& track = file.tracks[index];
					Json trackParameters = {{"type", "audio"}, {"timeBase", "linear"}};
					if (!track.name.empty())
						trackParameters["name"] = track.name;
					if (!track.clips.empty())
						if (const int channels = mediaFor(track.clips.front().media).at("channels").get<int>();
							channels <= g_maxFormatChannels)
							trackParameters["channels"] = channels;
					const ObjectId trackId = run("track.add", trackParameters).at("track").at("id").get<ObjectId>();
					tracks.push_back(trackId);
					ObjectId before = 0; // the clip before's event and its fade out, for a transition
					int64_t beforeFade = 0;
					for (size_t i = 0; i < track.clips.size(); ++i)
					{
						const omf::Clip& clip = track.clips[i];
						const ObjectId previous = std::exchange(before, 0);
						const Json& media = mediaFor(clip.media);
						const auto rate = media.at("sampleRate").get<double>();
						const auto mediaLength = media.at("length").get<int64_t>();
						const int64_t offset = std::clamp<int64_t>(frames(clip.offset, rate), 0, mediaLength);
						const int64_t length = std::min(frames(clip.length, rate), mediaLength - offset);
						if (length <= 0)
							continue; // nothing of the media file left to play
						const int64_t at = std::max<int64_t>(sampleAt(track, clip.position), 0);
						Json event = {{"track", trackId}, {"clip", media.at("clip")}, {"position", at},
							{"offset", offset}, {"length", length}};
						if (clip.gain.size() == 1 && !automation)
							event["volume"] = decibels(clip.gain.front().gain, g_maxEventVolume);
						const ObjectId id = run("audioEvent.add", event).at("event").at("id").get<ObjectId>();
						events.push_back(id);
						const EventSpan span = eventSpan(project, project.audioEvents.at(id));
						end = std::max(end, span.end);
						if (!clip.name.empty() && clip.name != file.media.at(clip.media).name)
							run("event.set", {{"events", {id}}, {"name", clip.name}});
						if (clip.gain.size() > 1 && !automation)
						{
							Json points = Json::array();
							for (const omf::GainPoint& point : clip.gain)
								points.push_back(
									{{"position",
										 std::clamp<int64_t>(
											 offset + frames(point.time - clip.position, rate), 0, mediaLength)},
										{"volume", decibels(point.gain, g_maxEventVolume)}});
							run("audioEvent.setVolumeCurve", {{"event", id}, {"points", points}});
						}
						// The clip's fades in frames of the media, the fade in first where they don't both fit.
						int64_t fadeIn = std::clamp<int64_t>(frames(clip.fadeIn, rate), 0, length);
						const int64_t fadeOut = std::clamp<int64_t>(frames(clip.fadeOut, rate), 0, length - fadeIn);
						// A transition's are its crossfade's: the clip before overlaps this one's start.
						if (clip.transition && previous != 0)
						{
							const EventSpan from = eventSpan(project, project.audioEvents.at(previous));
							const time::Samples overlap = from.end - span.start;
							if (from.start < span.start && overlap > 0 && from.end <= span.end)
							{
								const auto most = [overlap](const EventSpan& each)
								{ return static_cast<int64_t>(std::floor(static_cast<double>(overlap) / each.ratio)); };
								Json crossfade = crossfadeOf(track.clips[i - 1], clip, std::min(beforeFade, most(from)),
									std::min(fadeIn, most(span)));
								crossfade.update({{"from", previous}, {"to", id}});
								run("crossfade.set", crossfade);
								fadeIn = 0;
								if (beforeFade > 0)
									run("audioEvent.setFades", {{"event", previous}, {"fadeOut", {{"length", 0}}}});
							}
						}
						before = id;
						beforeFade = fadeOut;
						const auto fade = [](int64_t fadeLength, bool power)
						{ return Json{{"length", fadeLength}, {"shape", power ? "equalPower" : "linear"}}; };
						if (fadeIn > 0 || fadeOut > 0)
							run("audioEvent.setFades",
								{{"event", id}, {"fadeIn", fade(fadeIn, clip.fadeInPower)},
									{"fadeOut", fade(fadeOut, clip.fadeOutPower)}});
					}
					if (automation)
						if (const Json points = gainAutomation(
								track.clips, [&](double seconds)
								{ return std::max<int64_t>(sampleAt(track, seconds), 0); }, project.maxVolume);
							!points.empty())
						{
							const Json lane =
								run("automationLane.add", {{"track", trackId}, {"target", {{"type", "volume"}}}});
							run("automationPoint.add",
								{{"lane", lane.at("lane").at("id")}, {"points", points}, {"trim", false}});
						}
				}
				// Markers where the clips of the video tracks start, as references for importing the video files.
				if (parameters.value("videoMarkers", false))
				{
					Json markerTrack;
					for (const omf::Track& track : file.tracks)
						for (const omf::Clip& clip : track.clips)
						{
							if (track.kind != "video")
								break;
							if (markerTrack.is_null())
								markerTrack =
									run("track.add", {{"type", "marker"}, {"timeBase", "linear"}, {"name", "Video"}})
										.at("track")
										.at("id");
							markers.push_back(run("marker.add",
								{{"track", markerTrack},
									{"position", std::max<int64_t>(sampleAt(track, clip.position), 0)},
									{"name", clip.name.empty() ? track.name : clip.name}})
									.at("marker")
									.at("id"));
						}
				}
				// The project ends after what the import brings at the earliest.
				if (const double seconds = static_cast<double>(end) / project.sampleRate;
					seconds > project.setup.length)
					run("project.set", {{"length", std::min(seconds, g_maxProjectLength)}});
				// Import All Media Files: also those no imported clip plays, into the pool.
				if (parameters.value("importAllMedia", false))
					for (size_t index = 0; index < file.media.size(); ++index)
						mediaFor(index);
			}
			catch (...)
			{
				removeFiles(written);
				throw;
			}
			if (shiftSamples > 0)
			{
				const Json transport = context.call("transport.get");
				const bool retimed = project.tempo != tempoBefore;
				const auto later = [&](const Json& value)
				{
					const time::Samples at = value.get<time::Samples>();
					if (!retimed)
						return std::min<time::Samples>(at + shiftSamples, time::g_maxPosition);
					// The engine moves the transport, when the tempo map changes, to the same musical tick: put it
					// where the shift takes its old tick, so that it lands at the timecode the content kept.
					const time::Ticks tick = time::gridTicks(at, tempoBefore, project.sampleRate) + tickShift;
					return std::min<time::Samples>(
						tempoBefore.toSamples(tick, project.sampleRate), time::g_maxPosition);
				};
				Json locators = {{"left", later(transport.at("left"))}, {"right", later(transport.at("right"))}};
				if (!transport.at("lockPunchToLocators").get<bool>())
				{
					locators["punchInPosition"] = later(transport.at("punchInPosition"));
					locators["punchOutPosition"] = later(transport.at("punchOutPosition"));
				}
				context.call("transport.set", locators);
				context.call("transport.locate", {{"position", later(transport.at("position"))}});
			}
			return {{"tracks", std::move(tracks)}, {"media", std::move(mediaIds)}, {"events", std::move(events)},
				{"markers", std::move(markers)}};
		}

		// A media file's header for its media descriptor's Summary: a WAV or RF64 file's chunks up to the samples of
		// its data chunk, an AIFF file's up to those of its SSND chunk. Empty if it isn't such a file or can't be read.
		std::vector<uint8_t> headerOf(const fs::path& path, bool aiff)
		{
			std::ifstream in(path, std::ios::binary);
			std::vector<uint8_t> header;
			const auto read = [&in, &header](size_t size)
			{
				const size_t at = header.size();
				header.resize(at + size);
				return static_cast<bool>(
					in.read(reinterpret_cast<char*>(header.data() + at), static_cast<std::streamsize>(size)));
			};
			if (!read(12))
				return {};
			const std::string form(header.begin(), header.begin() + 4);
			if (aiff ? form != "FORM" : form != "RIFF" && form != "RF64")
				return {};
			const std::string samples = aiff ? "SSND" : "data";
			constexpr size_t limit = size_t{1} << 20;
			while (header.size() < limit && read(8))
			{
				const size_t chunk = header.size() - 8;
				if (std::equal(samples.begin(), samples.end(), header.begin() + static_cast<std::ptrdiff_t>(chunk)))
					return header;
				uint32_t size = 0; // big-endian in AIFF, little-endian in WAV
				for (size_t i = 0; i < 4; ++i)
					size |= uint32_t{header[chunk + (aiff ? 4 + i : 7 - i)]} << (8 * (3 - i));
				if (size >= limit || !read(size + (size & 1U))) // chunks are padded to an even size
					return {};
			}
			return {};
		}

		// Writes the sample frames from from to to of a media file into a WAV file, in sampleFormat or else in the
		// format they are stored in.
		void writePart(const MediaFile& media, const fs::path& target, std::optional<SampleFormat> sampleFormat,
			int64_t from, int64_t to)
		{
			const auto reader = AudioFileReader::open(media.path);
			WriteOptions options;
			options.sampleFormat = sampleFormat.value_or(reader->info().sampleFormat);
			options.sampleRate = reader->info().sampleRate;
			options.channels = reader->info().channels;
			const auto writer = AudioFileWriter::create(target.u8string(), options);
			reader->seek(from);
			constexpr int64_t block = 65536;
			std::vector<float> samples(static_cast<size_t>(block * options.channels));
			for (int64_t left = to - from; left > 0;)
			{
				const size_t frames = reader->read(samples.data(), static_cast<size_t>(std::min(left, block)));
				if (frames == 0)
					break; // the file is shorter than its media file's length
				writer->write(samples.data(), frames);
				left -= static_cast<int64_t>(frames);
			}
			writer->close();
		}

		// How a media file stores its samples. Throws CommandError when it can't be read.
		SampleFormat formatOf(const MediaFile& media)
		{
			try
			{
				return AudioFileReader::open(media.path)->info().sampleFormat;
			}
			catch (const AudioFileError& error)
			{
				throw CommandError("can't read the media file " + media.path + ": " + error.what());
			}
		}

		// The header of a WAV file of a media file's sample rate, channels and sample format, for the Summary of media
		// in another format. Throws CommandError when the media file can't be read.
		std::vector<uint8_t> waveHeaderOf(const MediaFile& media)
		{
			AudioFileInfo info;
			try
			{
				info = AudioFileReader::open(media.path)->info();
			}
			catch (const AudioFileError& error)
			{
				throw CommandError("can't read the media file " + media.path + ": " + error.what());
			}
			const bool floats =
				info.sampleFormat == SampleFormat::Float32 || info.sampleFormat == SampleFormat::Float64;
			const auto bits = static_cast<uint32_t>(bitsOf(info.sampleFormat));
			const auto channels = static_cast<uint32_t>(info.channels);
			const auto rate = static_cast<uint32_t>(std::lround(info.sampleRate));
			std::vector<uint8_t> header;
			const auto id = [&header](const char* text) { header.insert(header.end(), text, text + 4); };
			const auto number = [&header](uint32_t value, size_t size)
			{
				for (size_t i = 0; i < size; ++i)
					header.push_back(static_cast<uint8_t>(value >> (8 * i)));
			};
			id("RIFF");
			number(36, 4); // the size of what follows, without samples
			id("WAVE");
			id("fmt ");
			number(16, 4);
			number(floats ? 3 : 1, 2); // IEEE float or PCM
			number(channels, 2);
			number(rate, 4);
			number(rate * channels * bits / 8, 4); // bytes per second
			number(channels * bits / 8, 2);        // bytes per frame
			number(bits, 2);
			id("data");
			number(0, 4);
			return header;
		}

		// The amplitudes an event's volume and volume curve play the clip frames from from to to with, in straight
		// lines between points at parts of that stretch (0 to 1): the curve's own, and more where it bends between
		// them.
		std::vector<std::pair<double, double>> gainCurve(const AudioEvent& event, double from, double to)
		{
			const std::vector<GainPoint> points = gainPoints(event.volumeCurve);
			const double volume = std::pow(10.0, event.volume / 20.0);
			std::vector<std::pair<double, double>> curve;
			// A jump has the value that the curve reaches it with first.
			const auto add = [&](double at, bool reached)
			{
				curve.emplace_back(
					(at - from) / (to - from), volume * curveGain(points, reached ? std::nextafter(at, from) : at));
			};
			add(from, false);
			for (size_t i = 0; i < event.volumeCurve.size(); ++i)
			{
				const auto start = static_cast<double>(event.volumeCurve[i].position);
				const double end =
					i + 1 < event.volumeCurve.size() ? static_cast<double>(event.volumeCurve[i + 1].position) : start;
				if (start > from && start < to)
					add(start, start == end && i + 1 < event.volumeCurve.size());
				constexpr int steps = 16;
				for (int step = 1; step < steps && event.volumeCurve[i].curve != 0.0; ++step)
					if (const double at = start + ((end - start) * step / steps); at > from && at < to && end > start)
						add(at, false);
			}
			add(to, true);
			return curve;
		}

		// Collects what an export into an exchange file writes: the audio tracks parameters chooses with what they
		// play, and the media files it plays, embedded or referenced by their path. mutedLikeDeleted is
		// editing.treatMutedAudioLikeDeleted. The media files that it writes go into copied, for the caller to remove
		// if the export fails, those that are only embedded into temporary, to remove in any case.
		omf::Export collectExport(const Project& project, const Json& parameters, bool mutedLikeDeleted,
			std::vector<std::string>& copied, std::vector<std::string>& temporary)
		{
			const bool all = !parameters.contains("tracks");
			const auto chosen = parameters.value("tracks", std::vector<ObjectId>{});
			for (const ObjectId id : chosen)
			{
				const auto track = project.trackById.find(id);
				require(track != project.trackById.end(), "no track " + std::to_string(id));
				require(
					track->second.type == TrackType::Audio, "track " + std::to_string(id) + " isn't an audio track");
			}
			time::Samples start = 0;
			time::Samples end = std::numeric_limits<time::Samples>::max();
			if (parameters.contains("range"))
			{
				start = parameters.at("range").at("start").get<time::Samples>();
				end = parameters.at("range").at("end").get<time::Samples>();
				require(start >= 0 && end > start, "range must start at 0 or later and end after its start");
			}
			const bool embed = parameters.value("embedMedia", true);
			// OMF 1.0 files have no fades.
			const bool fades = parameters.value("fades", true) && parameters.value("version", 2) != 1;
			const bool mutedEvents = parameters.value("mutedEvents", false);
			const bool consolidate = parameters.value("consolidate", false);
			const double handle = parameters.value("handleLength", 0.0) / 1000.0; // seconds
			std::optional<SampleFormat> sampleFormat;
			if (parameters.contains("sampleSize"))
				sampleFormat = parameters.at("sampleSize") == 16 ? SampleFormat::Int16 : SampleFormat::Int24;
			const bool quantize = parameters.value("quantizeToFrames", false);
			const fs::path file = fs::u8path(parameters.at("file").get<std::string>());
			// Copy Media: the media files the exchange file refers to are copied, by default into a folder next to it,
			// where the files that consolidating or another sample size make go in any case.
			const fs::path mediaFolder = parameters.contains("mediaFolder")
				? fs::u8path(parameters.at("mediaFolder").get<std::string>())
				: file.parent_path() / fs::u8path(file.stem().u8string() + " Media");
			const bool copyMedia = parameters.value("copyMedia", false);
			std::set<std::string> taken;
			// A frame of the project's frame rate in sample frames, for quantizeToFrames.
			const time::FrameRate frameRate = project.setup.frameRate;
			const double frame = project.sampleRate * (frameRate.pullDown ? 1.001 : 1.0) /
				static_cast<double>(frameRate.framesPerSecond);

			omf::Export contents;
			contents.name = project.name;
			contents.sampleRate = project.sampleRate;
			contents.frameRate = frameRate;
			const fs::path outputFolder = file.parent_path();
			std::set<std::string> convertedNames;

			// A stretch of a media file or a pool clip (its ID) in sample frames: all of it unless consolidating.
			using Stretch = std::tuple<ObjectId, int64_t, int64_t>;
			std::map<Stretch, size_t> mediaIndex; // in contents.media
			const auto mediaOf = [&](const MediaFile& media, int64_t from, int64_t to)
			{
				const Stretch stretch{media.id, from, to};
				if (const auto known = mediaIndex.find(stretch); known != mediaIndex.end())
					return known->second;
				const fs::path path = fs::u8path(media.path);
				std::string extension = path.extension().u8string();
				std::transform(extension.begin(), extension.end(), extension.begin(),
					[](char c) { return static_cast<char>(std::tolower(static_cast<unsigned char>(c))); });
				const bool wave = extension == ".wav" || extension == ".wave";
				const bool aiff = extension == ".aif" || extension == ".aiff" || extension == ".aifc";
				// The media are described by the media file's own header. Media in other formats than WAV and AIFF
				// can't be embedded as they are: embedded, they are decoded to a WAV file at their sample rate and
				// channels; only referenced, a WAV header of their format describes them.
				std::vector<uint8_t> header = wave || aiff ? headerOf(path, aiff) : std::vector<uint8_t>{};
				// A part of the file, or all of it with another sample size, is written into a WAV file of its own.
				const bool rewrite = from > 0 || to < media.length || (sampleFormat && formatOf(media) != sampleFormat);
				const bool own = !header.empty() && !rewrite;
				const bool asAiff = aiff && own;
				bool embeddable = own;
				fs::path dataPath = path;
				if (!own && (embed || rewrite))
				{
					try
					{
						const fs::path& folder = embed ? outputFolder : mediaFolder;
						std::set<std::string>& inFolder = embed ? convertedNames : taken;
						if (!embed)
							fs::create_directories(folder);
						if (inFolder.empty())
							inFolder = takenNames(folder);
						const fs::path name = embed ? path.filename() : path.stem();
						dataPath = createFreeFile(folder, fs::u8path(name.u8string() + ".wav"), inFolder);
						(embed ? temporary : copied).push_back(dataPath.u8string());
						if (rewrite || sampleFormat) // convertSampleRate writes 32-bit float
							writePart(media, dataPath, sampleFormat, from, to);
						else
							convertSampleRate(media.path, {dataPath.u8string()}, media.sampleRate);
						header = headerOf(dataPath, false);
						embeddable = !header.empty();
					}
					catch (const std::exception& error)
					{
						throw CommandError("can't read the media file " + media.path + ": " + error.what());
					}
				}
				if (!embeddable)
					header = waveHeaderOf(media);
				const bool embedded = embed && embeddable;
				std::string locatorPath = rewrite ? dataPath.u8string() : media.path;
				if (!embedded && !rewrite && copyMedia)
				{
					try
					{
						fs::create_directories(mediaFolder);
						if (taken.empty())
							taken = takenNames(mediaFolder);
						const fs::path copy = createFreeFile(mediaFolder, path.filename(), taken);
						copied.push_back(copy.u8string());
						fs::copy_file(path, copy, fs::copy_options::overwrite_existing);
						locatorPath = copy.u8string();
					}
					catch (const std::exception& error)
					{
						throw CommandError("can't copy the media file " + media.path + ": " + error.what());
					}
				}
				if (embedded)
					locatorPath = dataPath.u8string();
				contents.media.push_back({path.stem().u8string(), media.sampleRate, to - from, asAiff,
					std::move(header), fs::u8path(locatorPath), embedded});
				return mediaIndex.emplace(stretch, contents.media.size() - 1).first->second;
			};
			std::map<Stretch, size_t> sourceIndex; // in contents.sources
			const auto sourceFor = [&](const Clip& poolClip, int64_t from, int64_t to)
			{
				const Stretch stretch{poolClip.id, from, to};
				if (const auto known = sourceIndex.find(stretch); known != sourceIndex.end())
					return known->second;
				contents.sources.push_back({poolClip.name, mediaOf(project.media.at(poolClip.media), from, to)});
				return sourceIndex.emplace(stretch, contents.sources.size() - 1).first->second;
			};

			// What each track plays, cut to the range: its events, inside their part if they are in one, which isn't
			// muted. Where events overlap, the one in front (stackKey) plays, as in playback (makePlaylist). A muted
			// event plays nothing: treated as deleted it hides nothing, else it silences what lies behind it. With
			// mutedEvents it is written with no volume, but only where nothing else plays if it hides nothing.
			struct Piece
			{
				const AudioEvent* event = nullptr;
				time::Samples eventStart = 0; // where the whole event starts
				time::Samples eventEnd = 0;
				double ratio = 1.0; // project samples per clip frame
				time::Samples from = 0;
				time::Samples to = 0;
				bool muted = false;
				bool behind = false; // all that isn't behind too
			};
			struct Plays
			{
				const Piece* piece = nullptr;
				time::Samples from = 0;
				time::Samples to = 0;
				const Crossfade* fadesIn = nullptr; // the crossfade from the one before, which it overlaps
				const Crossfade* fadesOut = nullptr;
			};
			// Where a crossfade plays, it replaces the later event's fade in and the earlier one's fade out
			// (playback.cpp, crossfades), so those aren't written.
			std::set<ObjectId> crossfadedOut;
			for (const auto& [eventId, event] : project.audioEvents)
				if (crossfadeApplies(project, event))
					crossfadedOut.insert(event.crossfade.from);
			time::Samples longest = 0;
			for (const ObjectId id : project.trackOrder())
			{
				const Track& track = project.trackById.at(id);
				if (track.type != TrackType::Audio ||
					(!all && std::find(chosen.begin(), chosen.end(), id) == chosen.end()))
					continue;
				std::vector<Piece> pieces;
				for (const auto& [eventId, event] : project.audioEvents)
				{
					bool muted = event.mute;
					bool behind = event.mute && mutedLikeDeleted;
					if (event.track != id || (behind && !mutedEvents))
						continue;
					const EventSpan span = eventSpan(project, event);
					time::Samples from = std::max(span.start, start);
					time::Samples to = std::min(span.end, end);
					if (event.part != 0)
					{
						const AudioPart& part = project.audioParts.at(event.part);
						if (part.mute && !mutedEvents)
							continue;
						muted = muted || part.mute;
						behind = behind || part.mute;
						const time::Samples partStart =
							time::toSamples(part.position, project.tempo, project.sampleRate);
						from = std::max(from, partStart);
						to = std::min(to,
							time::toSamples({part.position.base, part.position.value + part.length}, project.tempo,
								project.sampleRate));
					}
					if (to > from)
						pieces.push_back({&event, span.start, span.end, span.ratio, from, to, muted, behind});
				}
				// From edge to edge of the pieces, the one in front of those there plays.
				std::sort(pieces.begin(), pieces.end(), [](const Piece& a, const Piece& b) { return a.from < b.from; });
				std::vector<time::Samples> edges;
				for (const Piece& piece : pieces)
				{
					edges.push_back(piece.from);
					edges.push_back(piece.to);
				}
				std::sort(edges.begin(), edges.end());
				edges.erase(std::unique(edges.begin(), edges.end()), edges.end());
				std::set<std::tuple<bool, std::tuple<ObjectId, int64_t, ObjectId>, size_t>> there; // by stackKey
				std::vector<Plays> plays;
				size_t next = 0;
				for (size_t e = 0; e + 1 < edges.size(); ++e)
				{
					const time::Samples at = edges[e];
					for (; next < pieces.size() && pieces[next].from == at; ++next)
						there.emplace(!pieces[next].behind, stackKey(*pieces[next].event), next);
					// A piece that has ended leaves once it would be in front.
					while (!there.empty() && pieces[std::get<2>(*std::prev(there.end()))].to <= at)
						there.erase(std::prev(there.end()));
					if (there.empty())
						continue;
					const Piece& front = pieces[std::get<2>(*std::prev(there.end()))];
					if (front.muted && !mutedEvents)
						continue;
					if (!plays.empty() && plays.back().piece == &front && plays.back().to == at)
						plays.back().to = edges[e + 1];
					else
						plays.push_back({&front, at, edges[e + 1]});
				}
				// Where all of a crossfade plays, both of its events do, for a transition. One that starts before the
				// last one ends stays a cut.
				time::Samples crossfaded = 0;
				for (size_t i = 1; i < plays.size() && fades; ++i)
				{
					Plays& out = plays[i - 1];
					Plays& in = plays[i];
					const time::Samples overlapStart = in.piece->eventStart;
					const time::Samples overlapEnd = out.piece->eventEnd;
					const Crossfade& crossfade = in.piece->event->crossfade;
					if (crossfade.from != out.piece->event->id || out.piece->muted || in.piece->muted ||
						!crossfadeApplies(project, *in.piece->event) || out.to != in.from || out.from >= overlapStart ||
						in.to <= overlapEnd || in.piece->from != overlapStart || out.piece->to != overlapEnd ||
						crossfaded > overlapStart)
						continue;
					out.to = overlapEnd;
					out.fadesOut = &crossfade;
					in.from = overlapStart;
					in.fadesIn = &crossfade;
					crossfaded = overlapEnd;
				}
				// Quantize Events to Frames moves a clip to the nearest frame.
				const auto positionOf = [&](time::Samples from) -> time::Samples
				{
					const time::Samples position = from - start;
					return quantize ? std::llround(std::round(static_cast<double>(position) / frame) * frame)
									: position;
				};
				omf::Export::Track written;
				written.name = track.name;
				time::Samples at = 0;
				for (const Plays& each : plays)
				{
					const AudioEvent& event = *each.piece->event;
					// What would then overlap the clip before is cut off.
					time::Samples from = each.from;
					time::Samples position = positionOf(from);
					time::Samples overlap = std::max<time::Samples>(at - position, 0);
					if (overlap > 0 && each.fadesIn == nullptr)
					{
						from += overlap;
						position = at;
						overlap = 0;
					}
					// A muted clip makes room for the next audible one instead, wherever that moves.
					time::Samples to = each.to;
					if (each.piece->muted)
						if (const auto audible = std::find_if(plays.begin() + (&each - plays.data()), plays.end(),
								[](const Plays& later) { return !later.piece->muted; });
							audible != plays.end())
							to = std::min(to, from + positionOf(audible->from) - position);
					const time::Samples length = to - from;
					if (length <= 0)
						continue;
					const auto frameAt = [&](time::Samples sample)
					{
						return static_cast<double>(event.offset) +
							eventFrames(project, event, static_cast<double>(sample - each.piece->eventStart));
					};
					const Clip& poolClip = project.clips.at(event.clip);
					const MediaFile& media = project.media.at(poolClip.media);
					const double offset = frameAt(from);
					int64_t mediaStart = 0;
					int64_t mediaEnd = media.length;
					if (consolidate)
					{
						const double handles = handle * media.sampleRate;
						mediaStart = std::clamp<int64_t>(std::llround(offset - handles), 0, media.length - 1);
						mediaEnd =
							std::clamp<int64_t>(std::llround(frameAt(to) + handles), mediaStart + 1, media.length);
					}
					// The fades at its ends: its own, or the crossfade's, whose length of 0 is all of the overlap. They
					// take the same part of the overlap that quantizing leaves as of the project's.
					const auto crossfadeOver =
						[&](time::Samples frames, FadeShape shape, time::Samples original, time::Samples left)
					{
						Fade fade;
						fade.shape = shape;
						const auto whole = static_cast<double>(original);
						fade.length =
							std::llround((frames != 0 ? static_cast<double>(frames) : whole / each.piece->ratio) *
								static_cast<double>(left) / whole);
						return fade;
					};
					Fade fadeIn;
					if (each.fadesIn != nullptr)
						fadeIn = crossfadeOver(
							each.fadesIn->length, each.fadesIn->shape, (&each - 1)->to - each.from, overlap);
					else if (fades && from == each.piece->eventStart && !crossfadeApplies(project, event))
						fadeIn = event.fadeIn;
					Fade fadeOut;
					if (each.fadesOut != nullptr)
						fadeOut = crossfadeOver(each.fadesOut->outLength, each.fadesOut->outShape,
							each.to - (&each + 1)->from,
							std::max<time::Samples>(position + length - positionOf((&each + 1)->from), 0));
					else if (fades && to == each.piece->eventEnd && crossfadedOut.count(event.id) == 0)
						fadeOut = event.fadeOut;
					// The fades of the amplitude come closest to linear, S-curve (-6 dB half way) and exponential
					// ones, those of the power (-3 dB half way) to logarithmic and equal power ones.
					const auto fadeOver = [&](const Fade& fade)
					{
						return omf::Export::Fade{
							std::llround(std::min(
								static_cast<double>(fade.length) * each.piece->ratio, static_cast<double>(length))),
							fade.shape == FadeShape::Logarithmic || fade.shape == FadeShape::EqualPower};
					};
					omf::Export::Clip clip;
					clip.source = sourceFor(poolClip, mediaStart, mediaEnd);
					clip.position = position;
					clip.length = length;
					clip.offset = std::llround(
						(offset - static_cast<double>(mediaStart)) * project.sampleRate / media.sampleRate);
					clip.overlap = overlap;
					clip.fadeIn = fadeOver(fadeIn);
					clip.fadeOut = fadeOver(fadeOut);
					clip.dissolve = overlap > 0 && each.fadesIn->shape == FadeShape::Linear &&
						each.fadesIn->outShape == FadeShape::Linear && clip.fadeIn.length >= overlap &&
						written.clips.back().fadeOut.length >= overlap;
					if (each.piece->muted)
						clip.gain = {{0.0, 0.0}};
					else if (!event.volumeCurve.empty())
						clip.gain = gainCurve(event, offset, frameAt(to));
					else if (event.volume != 0.0)
						clip.gain = {{0.0, std::pow(10.0, event.volume / 20.0)}};
					written.clips.push_back(std::move(clip));
					at = position + length;
				}
				written.length = at;
				longest = std::max(longest, at);
				contents.tracks.push_back(std::move(written));
			}
			// The timecode of the file's start, to a frame, for as long as the longest track.
			contents.frames = std::llround(std::ceil(static_cast<double>(longest) / frame));
			contents.startFrame =
				std::llround(((project.setup.startTime * project.sampleRate) + static_cast<double>(start)) / frame);
			return contents;
		}

		// Writes an OMF 2.0 file: a composition with a track for each of the export's, whose clips refer to a master
		// mob for each source, which plays the source mob of its media file; or an OMF 1.0 file, whose clips refer to
		// the source mobs, with neither names, fades nor volumes.
		void writeOmf(const omf::Export& contents, const Json& parameters)
		{
			const bool first = parameters.value("version", 2) == 1;
			const bool volumes = parameters.value("clipVolume", true) && !first;
			const bool names = parameters.value("clipNames", true);
			// A mob ID names a mob across files, so each export's are its own: a random major and the mob's number.
			const uint32_t major = std::random_device{}();
			const auto now = static_cast<uint32_t>(std::time(nullptr));

			omf::Writer omf;
			if (first)
				omf.firstVersion();
			// The kinds of data: definitions, or in OMF 1.0 numbers (omfi:TrackType).
			std::vector<uint32_t> definitions;
			const auto dataKind = [&](const char* id, uint32_t number)
			{
				if (first)
					return number;
				definitions.push_back(omf.add("DDEF"));
				omf.text(definitions.back(), "OMFI:DDEF:DataKindID", id);
				return definitions.back();
			};
			const uint32_t sound = dataKind("omfi:data:Sound", 2);
			const uint32_t timecode = dataKind("omfi:data:Timecode", 3);
			const uint32_t rational = dataKind("omfi:data:Rational", 0); // which OMF 1.0 has none of
			const auto component = [&](const std::string& type, int64_t length, uint32_t kind)
			{
				const uint32_t object = omf.add(type.c_str());
				if (first)
				{
					omf.integer(object, "OMFI:CPNT:TrackKind", kind, "omfi:TrackType", 2);
					if (type != "SEQU") // as long as its components
						omf.integer(object, "OMFI:CLIP:Length", length);
					return object;
				}
				omf.reference(object, "OMFI:CPNT:DataKind", kind);
				omf.integer(object, "OMFI:CPNT:Length", length, "omfi:Length32");
				return object;
			};
			// An effect with the segments that are its arguments.
			std::map<std::string, uint32_t> effects;
			const auto effect =
				[&](const std::string& id, int64_t length, const std::vector<std::pair<int64_t, uint32_t>>& arguments)
			{
				const auto [definition, added] = effects.emplace(id, 0);
				if (added)
				{
					definition->second = omf.add("EDEF");
					omf.text(definition->second, "OMFI:EDEF:EffectID", id);
					definitions.push_back(definition->second);
				}
				std::vector<uint32_t> slots;
				for (const auto& [argument, segment] : arguments)
				{
					slots.push_back(omf.add("ESLT"));
					omf.integer(slots.back(), "OMFI:ESLT:ArgID", argument, "omfi:ArgIDType");
					omf.reference(slots.back(), "OMFI:ESLT:ArgValue", segment);
				}
				const uint32_t object = component("EFFE", length, sound);
				omf.reference(object, "OMFI:EFFE:EffectKind", definition->second);
				omf.references(object, "OMFI:EFFE:EffectSlots", slots);
				return object;
			};
			const auto number = [&](uint32_t object, const char* name, double value, const char* type)
			{
				constexpr uint32_t denominator = 1U << 20U; // the values are at most 4, a gain of 12 dB
				omf.rate(object, name, static_cast<uint32_t>(std::lround(value * denominator)), denominator, type);
			};
			// A segment with the volume of its clip: itself for 0 dB.
			const auto withVolume = [&](const omf::Export::Clip& clip, uint32_t segment)
			{
				if (!volumes || clip.gain.empty())
					return segment;
				uint32_t level = 0;
				if (clip.gain.size() == 1)
				{
					level = component("CVAL", clip.length, rational);
					number(level, "OMFI:CVAL:Value", clip.gain.front().second, "omfi:DataValue");
				}
				else
				{
					std::vector<uint32_t> points;
					for (const auto& [at, gain] : clip.gain)
					{
						points.push_back(omf.add("CTLP"));
						omf.reference(points.back(), "OMFI:CTLP:DataKind", rational);
						number(points.back(), "OMFI:CTLP:Time", at, "omfi:Rational");
						number(points.back(), "OMFI:CTLP:Value", gain, "omfi:DataValue");
					}
					level = component("VVAL", clip.length, rational);
					omf.integer(level, "OMFI:VVAL:Interpolation", 2, "omfi:InterpKind", 2); // straight lines
					omf.references(level, "OMFI:VVAL:PointList", points);
				}
				return effect("omfi:effect:MonoAudioGain", clip.length, {{-1, segment}, {1, level}});
			};
			// A clip of a mob, or of the original source for 0. offset counts in the edit rate of the track it is on.
			const auto clip = [&](uint32_t mob, int64_t offset, int64_t length, const omf::Export::Fade& fadeIn = {},
								  const omf::Export::Fade& fadeOut = {})
			{
				const uint32_t object = component("SCLP", length, sound);
				if (mob != 0)
					omf.uid(object, "OMFI:SCLP:SourceID", major, mob);
				else
					omf.set(object, "OMFI:SCLP:SourceID", "omfi:UID", std::vector<uint8_t>(12));
				if (first)
				{
					omf.integer(object, "OMFI:SCLP:SourceTrack", mob != 0 ? 1 : 0, "omfi:Int16", 2);
					omf.integer(object, "OMFI:SCLP:SourcePosition", offset);
				}
				else
				{
					omf.integer(object, "OMFI:SCLP:SourceTrackID", mob != 0 ? 1 : 0);
					omf.integer(object, "OMFI:SCLP:StartTime", offset, "omfi:Position32");
				}
				// Fades of the amplitude (FadeLinearAmp, 1) and of the power (FadeLinearPower, 2). The length counts in
				// the track's edit rate, the project's sample rate.
				const auto fade = [&](const omf::Export::Fade& each, const char* name)
				{
					if (each.length <= 0)
						return;
					const std::string prefix = std::string("OMFI:SCLP:Fade") + name;
					omf.integer(object, prefix + "Length", each.length, "omfi:Length32");
					omf.integer(object, prefix + "Type", each.power ? 2 : 1, "omfi:FadeType", 2);
				};
				fade(fadeIn, "In");
				fade(fadeOut, "Out");
				return object;
			};
			const auto slot =
				[&](double rate, int64_t track, const std::string& name, uint32_t segment, uint32_t denominator = 1)
			{
				if (first) // an OMF 1.0 track, whose component has its name and edit rate
				{
					const uint32_t object = omf.add("TRAK");
					omf.integer(object, "OMFI:TRAK:LabelNumber", track, "omfi:Int16", 2);
					omf.reference(object, "OMFI:TRAK:TrackComponent", segment);
					omf.rate(segment, "OMFI:CPNT:EditRate", static_cast<uint32_t>(std::lround(rate)), denominator,
						"omfi:ExactEditRate");
					if (!name.empty())
						omf.text(segment, "OMFI:CPNT:Name", name);
					return object;
				}
				const uint32_t object = omf.add("MSLT");
				const uint32_t description = omf.add("TRKD");
				omf.integer(description, "OMFI:TRKD:Origin", 0, "omfi:Position32");
				omf.integer(description, "OMFI:TRKD:TrackID", track);
				if (!name.empty())
					omf.text(description, "OMFI:TRKD:TrackName", name);
				omf.rate(object, "OMFI:MSLT:EditRate", static_cast<uint32_t>(std::lround(rate)), denominator);
				omf.reference(object, "OMFI:MSLT:TrackDesc", description);
				omf.reference(object, "OMFI:MSLT:Segment", segment);
				return object;
			};
			std::vector<uint32_t> mobs;
			std::vector<std::pair<uint32_t, uint32_t>> sourceMobs; // (ID, object)
			std::vector<std::pair<uint32_t, uint32_t>> mediaData;  // (its mob's ID, object)
			const auto mob = [&](const char* type, const std::string& name, const std::vector<uint32_t>& slots)
			{
				const uint32_t object = omf.add(first ? "MOBJ" : type);
				const auto id = static_cast<uint32_t>(mobs.size() + 1);
				omf.uid(object, "OMFI:MOBJ:MobID", major, id);
				if (!name.empty())
					omf.text(object, first ? "OMFI:CPNT:Name" : "OMFI:MOBJ:Name", name);
				omf.references(object, first ? "OMFI:TRKG:Tracks" : "OMFI:MOBJ:Slots", slots);
				omf.timeStamp(object, "OMFI:MOBJ:CreationTime", now);
				omf.timeStamp(object, "OMFI:MOBJ:LastModified", now);
				mobs.push_back(object);
				return std::pair{object, id};
			};

			std::vector<uint32_t> mediaIds; // the source mobs' IDs, by the export's media
			for (const omf::Export::Media& media : contents.media)
			{
				const auto [source, id] =
					mob("SMOB", media.name, {slot(media.sampleRate, 1, "", clip(0, 0, media.length))});
				mediaIds.push_back(id);
				sourceMobs.emplace_back(id, source);
				const uint32_t description = omf.add(media.aiff ? "AIFD" : "WAVD");
				omf.rate(description, "OMFI:MDFL:SampleRate", static_cast<uint32_t>(std::lround(media.sampleRate)));
				omf.integer(description, "OMFI:MDFL:Length", media.length, "omfi:Length32");
				omf.set(description, media.aiff ? "OMFI:AIFD:Summary" : "OMFI:WAVD:Summary", "omfi:DataValue",
					media.header);
				if (first)
					omf.integer(description, "OMFI:MDES:MobKind", 1, "omfi:PhysicalMobType", 2); // a file
				omf.reference(source, first ? "OMFI:MOBJ:PhysicalMedia" : "OMFI:SMOB:MediaDescription", description);
				// Whether the samples are in the OMF file or behind the locator.
				omf.set(
					description, "OMFI:MDFL:IsOMFI", "omfi:Boolean", {static_cast<uint8_t>(media.embedded ? 1 : 0)});
				if (media.embedded)
				{
					const uint32_t data = omf.add(media.aiff ? "AIFC" : "WAVE");
					omf.uid(data, "OMFI:MDAT:MobID", major, id);
					omf.setFile(data, media.aiff ? "OMFI:AIFC:Data" : "OMFI:WAVE:Data", "omfi:DataValue", media.file);
					mediaData.emplace_back(id, data);
				}
				else
				{
					const bool windows = fs::path::preferred_separator == '\\';
					const uint32_t locator = omf.add(windows ? "DOSL" : "UNXL");
					omf.text(locator, windows ? "OMFI:DOSL:PathName" : "OMFI:UNXL:PathName", media.file.u8string());
					omf.references(description, "OMFI:MDES:Locator", {locator});
				}
			}
			std::vector<uint32_t> sourceIds; // the mobs' IDs that clips refer to, by the export's sources
			for (const omf::Export::Source& source : contents.sources)
			{
				const uint32_t mediaId = mediaIds.at(source.media);
				if (first) // the clips refer to the source mobs: a master mob would only add the clip's name
				{
					sourceIds.push_back(mediaId);
					continue;
				}
				const omf::Export::Media& media = contents.media.at(source.media);
				const uint32_t track = slot(media.sampleRate, 1, "", clip(mediaId, 0, media.length));
				sourceIds.push_back(mob("MMOB", names ? source.name : std::string(), {track}).second);
			}

			std::vector<uint32_t> tracks;
			for (const omf::Export::Track& track : contents.tracks)
			{
				std::vector<uint32_t> components;
				int64_t at = 0;
				for (const omf::Export::Clip& each : track.clips)
				{
					if (each.position > at)
						components.push_back(component("FILL", each.position - at, sound));
					if (each.overlap > 0)
					{
						// The effect mixes the clips, whose fades are the crossfade's.
						const uint32_t transition = component("TRAN", each.overlap, sound);
						omf.reference(
							transition, "OMFI:TRAN:Effect", effect("omfi:effect:MonoAudioMixdown", each.overlap, {}));
						omf.integer(transition, "OMFI:TRAN:CutPoint", each.overlap / 2, "omfi:Position32");
						components.push_back(transition);
					}
					components.push_back(withVolume(
						each, clip(sourceIds.at(each.source), each.offset, each.length, each.fadeIn, each.fadeOut)));
					at = each.position + each.length;
				}
				const uint32_t sequence = component("SEQU", track.length, sound);
				omf.references(sequence, first ? "OMFI:SEQU:Sequence" : "OMFI:SEQU:Components", components);
				tracks.push_back(
					slot(contents.sampleRate, static_cast<int64_t>(tracks.size() + 1), track.name, sequence));
			}
			const time::FrameRate frameRate = contents.frameRate;
			const uint32_t startClip = component("TCCP", contents.frames, timecode);
			omf.integer(
				startClip, first ? "OMFI:TCCP:StartTC" : "OMFI:TCCP:Start", contents.startFrame, "omfi:Position32");
			omf.integer(startClip, "OMFI:TCCP:FPS", frameRate.framesPerSecond, "omfi:UInt16", 2);
			if (first)
				omf.integer(startClip, "OMFI:TCCP:Flags", frameRate.dropFrame ? 1 : 0);
			else
				omf.set(startClip, "OMFI:TCCP:Drop", "omfi:Boolean", {uint8_t{frameRate.dropFrame}});
			tracks.push_back(slot(frameRate.framesPerSecond * (frameRate.pullDown ? 1000.0 : 1.0),
				static_cast<int64_t>(tracks.size() + 1), "", startClip, frameRate.pullDown ? 1001 : 1));
			const auto [composition, compositionId] = mob("CMOB", contents.name, tracks);

			// The header lists the mobs and the media data, as other applications expect.
			const std::vector<uint32_t> spine = omf.objects();
			const uint32_t head = omf.add("HEAD");
			const std::string prefix = first ? "OMFI:" : "OMFI:HEAD:";
			omf.set(head, prefix + "ByteOrder", "omfi:Int16", {'I', 'I'});
			omf.timeStamp(head, prefix + "LastModified", now);
			omf.set(head, prefix + "Version", "omfi:VersionType", {static_cast<uint8_t>(first ? 1 : 2), 0});
			if (first)
			{
				omf.references(head, "OMFI:ObjectSpine", spine);
				omf.mobIndex(head, "OMFI:CompositionMobs", major, {{compositionId, composition}});
				omf.mobIndex(head, "OMFI:SourceMobs", major, sourceMobs);
				omf.mobIndex(head, "OMFI:MediaData", major, mediaData);
			}
			else
			{
				std::vector<uint32_t> data;
				data.reserve(mediaData.size());
				for (const auto& [id, object] : mediaData)
					data.push_back(object);
				omf.references(head, "OMFI:HEAD:Mobs", mobs);
				omf.references(head, "OMFI:HEAD:PrimaryMobs", {composition});
				omf.references(head, "OMFI:HEAD:MediaData", data);
				omf.references(head, "OMFI:HEAD:DefinitionObjects", definitions);
			}
			omf.save(fs::u8path(parameters.at("file").get<std::string>()));
		}
	}

	Json importExchangeFile(ProjectModel& model, Project& project, CommandContext& context, const fs::path& mediaFolder,
		const ExchangeFile& exchange)
	{
		return importFile(model, project, context, mediaFolder, exchange);
	}

	Json exportExchangeFile(
		ProjectModel& model, CommandContext& context, const std::function<void(const omf::Export&)>& write)
	{
		const Project& project = model.project();
		const bool mutedLikeDeleted =
			context.call("settings.get", {{"key", "editing.treatMutedAudioLikeDeleted"}}).at("value").get<bool>();
		// Media files converted for embedding, removed when the export ends, whether it succeeds or not.
		struct TemporaryFiles
		{
			std::vector<std::string> paths;
			~TemporaryFiles() { removeFiles(paths); }
		} temporary;
		std::vector<std::string> copied;
		try
		{
			const omf::Export contents =
				collectExport(project, context.parameters(), mutedLikeDeleted, copied, temporary.paths);
			try
			{
				write(contents);
			}
			catch (const std::runtime_error& error)
			{
				throw CommandError(error.what());
			}
			// The media files that the file refers to where they are stay with it: closing or reverting the project
			// without saving deletes its new files, and those it points at wouldn't be there any more (#3318). Not
			// those it has in it, nor the copies and the files it made for consolidating, another sample size or a
			// format that it embeds as WAV.
			std::set<std::string> own; // the project's media files, as fileKey names them
			for (const auto& [id, media] : project.media)
				own.insert(fileKey(fs::u8path(media.path)));
			std::vector<std::string> referred;
			for (const omf::Export::Media& media : contents.media)
				if (!media.embedded && own.count(fileKey(media.file)) != 0)
					referred.push_back(media.file.u8string());
			model.keepFiles(referred);
			size_t events = 0;
			for (const omf::Export::Track& track : contents.tracks)
				events += track.clips.size();
			return {{"tracks", contents.tracks.size()}, {"events", events}};
		}
		catch (...)
		{
			removeFiles(copied);
			throw;
		}
	}

	void registerOmfCommands(ProjectModel& model, Engine& engine, std::function<fs::path()> mediaFolder)
	{
		const Json integer = {{"type", "integer"}};
		const Json ids = {{"type", "array"}, {"items", integer}};
		const Json file = {{"type", "string"}};

		ProjectModel::addControl(engine,
			{"omfFile.tracks", 1,
				"Lists the tracks of an OMF 1.0 or 2.0 file's compositions but their timecode tracks (the OMF Import "
				"Options dialog, reference manual p. 1550): name (empty without one), type (audio, video or other) "
				"and the number of clips, for audio and video tracks. Their indexes are what omfFile.import's tracks "
				"are.",
				{{"type", "object"}, {"additionalProperties", false}, {"properties", {{"file", file}}},
					{"required", {"file"}}},
				{{"type", "object"},
					{"properties",
						{{"tracks",
							{{"type", "array"},
								{"items",
									{{"type", "object"},
										{"properties",
											{{"name", {{"type", "string"}}}, {"type", {{"type", "string"}}},
												{"clips", integer}}},
										{"required", {"name", "type", "clips"}}}}}}}},
					{"required", {"tracks"}}},
				true},
			[](CommandContext& context)
			{
				Json tracks = Json::array();
				for (const omf::Track& track : readFile(context.parameters().at("file").get<std::string>()).tracks)
					tracks.push_back({{"name", track.name}, {"type", track.kind}, {"clips", track.clips.size()}});
				return Json{{"tracks", std::move(tracks)}};
			});

		ProjectModel::addControl(engine,
			{"omfFile.export", 1,
				"Exports audio tracks into an OMF file (File > Export > OMF, reference manual pp. 1551-1553): "
				"tracks (default every audio track) in track order, each with what it plays, as clips of the pool "
				"clips' media files, as playback plays it: what their audio part doesn't play is left out, and where "
				"events overlap the one in front (event.toFront) plays. A muted event plays nothing; with the user "
				"setting editing.treatMutedAudioLikeDeleted off it also silences what lies behind it. An empty tracks "
				"exports no track. range {start, end} in sample frames (From Left to Right "
				"Locator) exports only that, moved to the file's start. embedMedia (default true, Export All to One "
				"File) puts the media files into the OMF file: WAV and AIFF files as they are, media files in other "
				"formats decoded to WAV at their sample rate and channels; false (Export Media File References) "
				"refers to them by their path. copyMedia (default false, Copy Media) "
				"copies the media files the file refers to into mediaFolder (default: the folder <file's name> Media "
				"next to it), under free names, and refers to the copies. consolidate (default false, Consolidate "
				"Events) writes only the portions of the media files that the clips play, each into a WAV file of its "
				"own, with handleLength milliseconds (default 0, Handle Length) more on either side as far as the "
				"file goes; sampleSize 16 or 24 (Export Sample Size) converts media files to that many bits. The files "
				"these two make go into the OMF file, or into mediaFolder even without copyMedia. version 2 (the "
				"default, OMF 2.0 File) or 1 (OMF 1.0 File), which has no clip names, fades, crossfades and volumes: "
				"fades (default true, Use Fade Curves) "
				"writes the events' fades: linear, S-curve and exponential ones as fades of the amplitude, "
				"logarithmic and equal power ones of the power; an end the export cuts has none. A crossfade that "
				"plays as a whole becomes a transition, else a cut. clipVolume (default true, Export Clip-Based "
				"Volume) writes the events' volumes and volume curves, clipNames (default true, Export Clip Names) "
				"the names of their clips. "
				"quantizeToFrames (default false) moves each clip to the nearest frame of "
				"the project's frame rate from the file's start, cutting off what would overlap the clip before. A "
				"media file that can't be read or copied is refused. The file's timecode starts at the project's start "
				"time, or the range's start. Warping and video aren't exported. "
				"Returns the number of tracks and clips written.",
				{{"type", "object"}, {"additionalProperties", false},
					{"properties",
						{{"file", file}, {"tracks", ids}, {"embedMedia", {{"type", "boolean"}}},
							{"copyMedia", {{"type", "boolean"}}}, {"mediaFolder", file},
							{"fades", {{"type", "boolean"}}}, {"quantizeToFrames", {{"type", "boolean"}}},
							{"clipVolume", {{"type", "boolean"}}}, {"clipNames", {{"type", "boolean"}}},
							{"consolidate", {{"type", "boolean"}}},
							{"handleLength", {{"type", "number"}, {"minimum", 0}}},
							{"sampleSize", {{"type", "integer"}, {"enum", {16, 24}}}},
							{"version", {{"type", "integer"}, {"enum", {1, 2}}}},
							{"range",
								{{"type", "object"}, {"additionalProperties", false},
									{"properties", {{"start", integer}, {"end", integer}}},
									{"required", {"start", "end"}}}}}},
					{"required", {"file"}}},
				{{"type", "object"}, {"properties", {{"tracks", integer}, {"events", integer}}},
					{"required", {"tracks", "events"}}},
				true, false, true},
			[&model](CommandContext& context)
			{
				return exportExchangeFile(model, context,
					[&context](const omf::Export& contents) { writeOmf(contents, context.parameters()); });
			});

		model.addEdit(engine,
			{"omfFile.import", 1,
				"Imports the audio tracks of an OMF 1.0 or 2.0 file (File > Import > OMF, reference manual pp. "
				"1549-1551): "
				"each becomes a new linear audio track, named as in the file, with an audio event for each of its "
				"clips, at its time from the composition's start plus position (sample frames from the project "
				"start, default 0). With placement timecode (Import at Timecode Position) each clip goes to its own "
				"timecode in the project instead, also where the project's frame rate differs from the file's; with "
				"absolute (Import at Absolute Time) the first one's start does and the others keep their distances in "
				"time. Without a timecode track in the file, both start at the project's start; a timecode before that "
				"is refused. The project gets longer where the events need it. tracks chooses them by their index in "
				"omfFile.tracks (default: every audio "
				"track). importAllMedia (default false, Import All Media Files) also adds the file's other audio "
				"media files, with a clip each, to the pool. Media files the OMF file contains are written into the "
				"project's media folder (in a "
				"project without a file, into the folder its recordings go to); the others are taken from where the "
				"OMF file says or, failing that, from its folder or its folder <name> Media. The clips' fades become "
				"the events' (of the power: equalPower, else linear), transitions crossfades, and the clips' volumes "
				"the "
				"events' volumes and volume curves, or with clipGainAsAutomation (default false, Import Clip Gain as "
				"Automation) volume automation on the tracks. videoMarkers (default false) adds a marker track with a "
				"marker where each clip of the file's video tracks starts; video isn't imported. One undo step. "
				"Returns the new tracks, media files, events and markers.",
				{{"type", "object"}, {"additionalProperties", false},
					{"properties",
						{{"file", file}, {"position", {{"type", "integer"}, {"minimum", 0}}},
							{"placement", {{"type", "string"}, {"enum", {"position", "timecode", "absolute"}}}},
							{"importAllMedia", {{"type", "boolean"}}}, {"videoMarkers", {{"type", "boolean"}}},
							{"clipGainAsAutomation", {{"type", "boolean"}}},
							{"tracks", {{"type", "array"}, {"items", {{"type", "integer"}, {"minimum", 0}}}}}}},
					{"required", {"file"}}},
				{{"type", "object"},
					{"properties", {{"tracks", ids}, {"media", ids}, {"events", ids}, {"markers", ids}}},
					{"required", {"tracks", "media", "events", "markers"}}},
				false},
			"Import OMF file",
			[&model, mediaFolder = std::move(mediaFolder)](Project& project, CommandContext& context)
			{
				const std::string path = context.parameters().at("file").get<std::string>();
				ExchangeFile exchange;
				exchange.model = readFile(path);
				exchange.copyEmbedded = [path](const omf::Media& media, const fs::path& target)
				{
					try
					{
						omf::copyMedia(fs::u8path(path), media, target);
					}
					catch (const omf::Error& error)
					{
						throw CommandError(error.what());
					}
				};
				return importExchangeFile(model, project, context, mediaFolder(), exchange);
			});
	}
}
