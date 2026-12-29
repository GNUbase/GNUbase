// SPDX-License-Identifier: GPL-3.0-or-later
// Video export (#198, reference manual pp. 1535-1542): Replace Audio in Video. Each selected video event's file is
// copied into a new MP4 file with a stereo output bus's mixdown embedded in place of its audio, rendered by the audio
// mixdown's own render (mixdown.cpp). The video pictures are not decoded or re-encoded, so the source video must be
// H.264 in a MOV or MP4 file (p. 1537). Rendering New Video File needs an H.264 encoder, which Kuhbeat doesn't have
// yet; docs/features/video.md describes what is there and what isn't.
#include "engine/audio/audioengine.h"

#include "engine/audio/mixdown.h"
#include "engine/audiofile/audiofile.h"
#include "engine/audiofile/file.h"
#include "engine/audiofile/movieexport.h"
#include "engine/engine.h"
#include "engine/jobs/jobs.h"
#include "engine/media/backup.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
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

		// A job's progress within one step of several, which it forwards scaled into the step's share.
		class ScaledProgress final : public JobContext
		{
		public:
			ScaledProgress(JobContext& parent, double from, double to, std::string prefix)
				: m_parent(parent), m_from(from), m_to(to), m_prefix(std::move(prefix))
			{
			}

			bool cancelled() const override { return m_parent.cancelled(); }

			void progress(double fraction, const std::string& detail) override
			{
				m_parent.progress(m_from + ((m_to - m_from) * fraction), m_prefix + detail);
			}

			Json command(std::string name, Json parameters) override
			{
				return m_parent.command(std::move(name), std::move(parameters));
			}

			void missingFile(const std::string& path) override { m_parent.missingFile(path); }

		private:
			JobContext& m_parent;
			double m_from;
			double m_to;
			std::string m_prefix;
		};

		// A folder of the temporary folder for the job's WAV and MP3 files, not made yet.
		std::string temporaryFolder()
		{
			std::error_code error;
			fs::path base = fs::temp_directory_path(error);
			if (error || base.empty())
			{
				base = fs::current_path(error);
				require(!error, "there is no temporary folder for the video export");
			}
			static std::atomic<uint64_t> counter{0};
			const auto now = std::chrono::steady_clock::now().time_since_epoch().count();
			for (uint64_t attempt = 0; attempt < 100; ++attempt)
			{
				const fs::path candidate = base /
					("gnubase-video-" + std::to_string(now) + "-" + std::to_string(counter.fetch_add(1)) + "-" +
						std::to_string(attempt));
				if (!fs::exists(candidate, error) && !error)
					return candidate.u8string();
				error.clear();
			}
			throw CommandError("can't find a free name in the temporary folder for the video export");
		}

		// Converts the stereo mixdown in wavPath into an MP3 file at path, at 192 kbit/s as the reference's embedded
		// audio (p. 1538). Returns the frames written.
		int64_t encodeMp3(const std::string& wavPath, const std::string& path, double sampleRate, JobContext& job)
		{
			std::unique_ptr<AudioFileReader> reader;
			try
			{
				reader = AudioFileReader::open(wavPath);
			}
			catch (const AudioFileError& problem)
			{
				throw CommandError(std::string("can't read the rendered audio: ") + problem.what());
			}
			const AudioFileInfo info = reader->info();
			require(info.channels == 2, "the channel to embed in the video is not stereo");
			require(std::fabs(info.sampleRate - sampleRate) < 0.5, "the rendered audio is at another sample rate");
			WriteOptions options;
			options.format = AudioFormat::Mp3;
			options.sampleFormat = SampleFormat::Int16;
			options.sampleRate = sampleRate;
			options.channels = 2;
			options.mp3BitRate = 192; // AAC LC at 192 kbit/s in the reference, p. 1538; MP3 as the closest encoder
			options.mp3HighQuality = false;
			std::unique_ptr<AudioFileWriter> writer;
			try
			{
				writer = AudioFileWriter::create(path, options);
			}
			catch (const AudioFileError& problem)
			{
				throw CommandError(std::string("can't encode the audio for the video: ") + problem.what());
			}
			constexpr size_t gChunk = 4096;
			std::vector<float> buffer(gChunk * 2);
			int64_t frames = 0;
			try
			{
				for (;;)
				{
					job.checkCancelled();
					const size_t got = reader->read(buffer.data(), gChunk);
					if (got == 0)
						break;
					writer->write(buffer.data(), got);
					frames += static_cast<int64_t>(got);
				}
				writer->close();
			}
			catch (const AudioFileError& problem)
			{
				throw CommandError(std::string("can't encode the audio for the video: ") + problem.what());
			}
			require(frames > 0, "the audio mixdown is empty");
			return frames;
		}

		struct ReplaceItem
		{
			ObjectId event = 0;
			ObjectId media = 0;
			std::string source;
			std::string target;
			std::string targetName;
			double delaySeconds = 0.0;
			Jobs::Work render;
		};

		const Json* findById(const Json& array, ObjectId id)
		{
			for (const Json& item : array)
				if (item.is_object() && item.contains("id") && item.at("id") == id)
					return &item;
			return nullptr;
		}
	}

	void AudioEngine::registerVideoExportCommands(Engine& engine)
	{
		const Json id = {{"type", "integer"}};
		const Json replaceParameters = {{"type", "object"}, {"additionalProperties", false},
			{"properties",
				{{"events", {{"type", "array"}, {"minItems", 1}, {"items", id}}},
					{"folder", {{"type", "string"}, {"minLength", 1}}}, {"fileSuffix", {{"type", "string"}}},
					{"channel", id}, {"realTime", {{"type", "boolean"}}}, {"overwrite", {{"type", "boolean"}}}}},
			{"required", {"events", "folder"}}};
		const Json replaceResult = {
			{"type", "object"}, {"properties", {{"job", Jobs::schema()}}}, {"required", {"job"}}};
		engine.registerCommand(
			{"video.replaceAudio", 1,
				"Replaces the audio of video files with a stereo output bus's mixdown (Replace Audio in Video, "
				"reference "
				"manual pp. 1536-1538). events are the project's video events whose media files are copied, one output "
				"file per event, into folder as <source file name><fileSuffix>.mp4; the source files must be H.264 "
				"video in MOV or MP4 containers. The output has the source's video stream, copied without "
				"re-encoding, and an audio track with the mixdown of channel (a stereo output bus; default: the main "
				"mix) over the event's project range, placed at the event's offset into the video, with silence where "
				"the event is trimmed. The project's sample rate must be 44100 or 48000 Hz (p. 1540). The audio is "
				"MP3 at 192 kbit/s constant rate in the MP4 audio track until Kuhbeat has an AAC encoder. realTime "
				"renders as mixdown.export's realTime does. An existing output file is refused unless overwrite is "
				"true. Returns a cancellable job; its result has files, each with event, media, video, name, path and "
				"frames (the frames the audio track plays).",
				replaceParameters, replaceResult, false},
			[this, &engine](CommandContext& context)
			{
				const Json& parameters = context.parameters();
				const Json project = context.call("project.get");
				const double projectRate = project.at("sampleRate").get<double>();
				const auto rate = static_cast<int>(std::llround(projectRate));
				require(rate == 44100 || rate == 48000,
					"video export supports sample rates of 44100 and 48000 Hz only, not " + std::to_string(rate) +
						" Hz; set the project's sample rate first");
				const std::vector<ObjectId> events = parameters.at("events").get<std::vector<ObjectId>>();
				require(!events.empty(), "give one or more video events");
				require(std::set<ObjectId>(events.begin(), events.end()).size() == events.size(),
					"events names a video event twice");

				// The stereo output bus whose mixdown is embedded.
				const Json& busses = project.at("busses");
				const Json* bus = nullptr;
				if (parameters.contains("channel"))
				{
					const ObjectId channel = parameters.at("channel").get<ObjectId>();
					bus = findById(busses, channel);
					require(bus != nullptr,
						"there is no output bus " + std::to_string(channel) + "; give a stereo output bus");
				}
				else
				{
					for (const Json& candidate : busses)
						if (candidate.value("mainMix", false))
							bus = &candidate;
					require(bus != nullptr, "there is no main mix; give a stereo output bus as channel");
				}
				require(bus->at("direction") == "output" && bus->at("format") == "stereo",
					"the channel to embed must be a stereo output bus, not " + bus->at("format").get<std::string>() +
						" " + bus->at("direction").get<std::string>() + " " + bus->at("name").get<std::string>());
				const ObjectId busId = bus->at("id").get<ObjectId>();

				const std::string folder = parameters.at("folder").get<std::string>();
				const std::string suffix = parameters.value("fileSuffix", std::string());
				const bool realTime = parameters.value("realTime", false);
				const bool overwrite = parameters.value("overwrite", false);
				const Json listed = context.call("videoEvent.list");
				const Json& videoEvents = listed.at("events");
				const Json& media = project.at("media");
				std::shared_ptr<const Project> document;
				const std::string tempFolder = temporaryFolder();
				std::vector<ReplaceItem> items;
				std::set<std::string> targets;
				for (size_t index = 0; index < events.size(); ++index)
				{
					const Json* event = findById(videoEvents, events[index]);
					require(event != nullptr, "no video event " + std::to_string(events[index]));
					const ObjectId mediaId = event->at("media").get<ObjectId>();
					const Json* file = findById(media, mediaId);
					require(file != nullptr, "no media file " + std::to_string(mediaId));
					require(file->contains("video") && file->at("video").is_object(),
						"media file " + std::to_string(mediaId) + " has no video stream");
					const std::string source = file->at("path").get<std::string>();
					const double framesPerSecond = file->at("video").at("framesPerSecond").get<double>();
					require(framesPerSecond > 0.0, "media file " + std::to_string(mediaId) + " has no frame rate");
					const std::string stem = fs::u8path(source).stem().u8string();
					require(!stem.empty(), "media file " + source + " has no file name");
					const std::string targetName = safeFileName(stem + suffix) + ".mp4";
					const fs::path targetPath = fs::u8path(folder) / fs::u8path(targetName);
					std::error_code error;
					if (!overwrite && fs::exists(targetPath, error))
						throw CommandError("the file " + targetPath.u8string() +
							" exists already; choose another folder or add to the video file name");
					const std::string target = targetPath.u8string();
					if (!targets.insert(target).second)
						throw CommandError("two video events would write the same file " + target +
							"; give them different source files or a file name suffix");
					const int64_t start = event->at("positionSamples").get<int64_t>();
					const int64_t end = event->at("endSamples").get<int64_t>();
					require(end > start, "video event " + std::to_string(events[index]) + " has an empty range");
					const int64_t offset = event->value("offset", int64_t{0});
					const Json settings = {{"folder", tempFolder}, {"name", "audio-" + std::to_string(index)},
						{"channels", Json::array({busId})}, {"start", start}, {"end", end}, {"format", "wav"},
						{"sampleFormat", "float32"}, {"sampleRate", projectRate}, {"channelMode", "interleaved"},
						{"conflicts", "overwrite"}, {"realTime", realTime}, {"afterExport", "nothing"}};
					ReplaceItem item;
					item.event = events[index];
					item.media = mediaId;
					item.source = source;
					item.target = target;
					item.targetName = targetName;
					item.delaySeconds = static_cast<double>(offset) / framesPerSecond;
					item.render = exportWork(settings, project, document);
					items.push_back(std::move(item));
				}
				const fs::path folderPath = fs::u8path(folder);
				return engine.startJob("video.replaceAudio",
					[items = std::move(items), folderPath, tempFolderPath = fs::u8path(tempFolder), rate, overwrite](
						JobContext& job) -> Json
					{
						std::vector<std::string> made;
						const auto cleanup = [&]
						{
							std::error_code ignored;
							for (const std::string& file : made)
								fs::remove(fs::u8path(file), ignored);
							fs::remove_all(tempFolderPath, ignored);
						};
						try
						{
							std::error_code error;
							fs::create_directories(folderPath, error);
							require(
								!error, "can't create the folder " + folderPath.u8string() + ": " + error.message());
							fs::create_directories(tempFolderPath, error);
							require(!error, "can't create the temporary folder: " + error.message());
							Json files = Json::array();
							const size_t count = items.size();
							for (size_t index = 0; index < count; ++index)
							{
								const ReplaceItem& item = items[index];
								const double base = static_cast<double>(index) / static_cast<double>(count);
								const double share = 1.0 / static_cast<double>(count);
								const std::string prefix = count > 1
									? "Video " + std::to_string(index + 1) + "/" + std::to_string(count) + ": "
									: "";
								job.checkCancelled();
								ScaledProgress render(job, base, base + (share * 0.8), prefix);
								const Json rendered = item.render(render);
								job.checkCancelled();
								const Json& renderedFiles = rendered.at("files");
								require(!renderedFiles.empty(), "the audio mixdown wrote no file");
								const std::string wavPath = renderedFiles.at(0).at("path").get<std::string>();
								job.progress(base + (share * 0.85), prefix + "Encoding audio");
								const fs::path mp3Path =
									tempFolderPath / fs::u8path("audio-" + std::to_string(index) + ".mp3");
								const int64_t frames =
									encodeMp3(wavPath, mp3Path.u8string(), static_cast<double>(rate), job);
								job.checkCancelled();
								job.progress(base + (share * 0.95), prefix + "Writing " + item.targetName);
								detail::MovieAudioReplacement replacement;
								replacement.source = item.source;
								replacement.audio = mp3Path.u8string();
								replacement.target = item.target;
								replacement.sampleRate = static_cast<double>(rate);
								replacement.audioFrames = frames;
								replacement.delaySeconds = item.delaySeconds;
								replacement.overwrite = overwrite;
								int64_t played = 0;
								try
								{
									played = detail::replaceMovieAudio(replacement);
								}
								catch (const AudioFileError& problem)
								{
									throw CommandError(problem.what());
								}
								made.push_back(item.target);
								std::error_code ignored;
								fs::remove(fs::u8path(wavPath), ignored);
								fs::remove(mp3Path, ignored);
								files.push_back({{"event", item.event}, {"media", item.media}, {"video", item.source},
									{"name", item.targetName},
									{"path", fs::absolute(fs::u8path(item.target)).u8string()}, {"frames", played}});
								job.progress(base + share, prefix + item.targetName);
							}
							std::error_code ignored;
							fs::remove_all(tempFolderPath, ignored);
							return {{"files", std::move(files)}};
						}
						catch (...)
						{
							cleanup();
							throw;
						}
					});
			});
	}
}
