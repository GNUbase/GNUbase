// SPDX-License-Identifier: GPL-3.0-or-later
// Audio file import (#92): audioFile.import reads, converts and splits files as a job, off the command thread, and adds
// them as one undo step when it finishes; copies are made by a second job, like media.add's.
#include "engine/audiofile/audiofile.h"
#include "engine/audiofile/resampler.h"
#include "engine/audiofile/rexfile.h"
#include "engine/document/channelformat.h"
#include "engine/document/document.h"
#include "engine/document/hitpoints.h"
#include "engine/document/multichannel.h"
#include "engine/document/omfcommands.h"
#include "engine/document/projectmodel.h"
#include "engine/engine.h"
#include "engine/jobs/jobs.h"
#include "engine/media/backup.h"
#include "engine/media/medialibrary.h"
#include "engine/time/tempomap.h"

#include <cmath>
#include <cstddef>
#include <exception>
#include <filesystem>
#include <set>
#include <stdexcept>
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

		AudioFileInfo readInfo(const std::string& path)
		{
			try
			{
				return AudioFileReader::open(path)->info();
			}
			catch (const AudioFileError& error)
			{
				throw CommandError(error.what());
			}
		}

		// Writes the files that path becomes in the media folder: a WAV file at the project's sample rate, or with
		// split a mono WAV file per channel, named after path and the channel with separator between them. Returns
		// their paths and adds them to written. Reports its progress to job and stops when it is cancelled.
		std::vector<std::string> convertInto(const fs::path& folder, const std::string& path, const AudioFileInfo& info,
			double sampleRate, bool split, const std::string& separator, std::vector<std::string>& written,
			JobContext& job, double base, double share)
		{
			require(!folder.empty(), "there is no folder to convert " + path + " into: save the project first");
			const std::string detail = fs::u8path(path).filename().u8string();
			job.checkCancelled();
			job.progress(base, detail);
			job.checkCancelled();
			std::error_code error;
			fs::create_directories(folder, error);
			require(!error, "can't create " + folder.u8string() + ": " + error.message());
			const std::string stem = fs::u8path(path).stem().u8string();
			std::vector<std::string> outputs;
			try
			{
				std::set<std::string> taken = takenNames(folder); // one listing for all channels
				for (int channel = 0; channel < (split ? info.channels : 1); ++channel)
				{
					const std::string name = split ? stem + separator + splitChannelName(info.channels, channel) : stem;
					outputs.push_back(createFreeFile(folder, fs::u8path(name + ".wav"), taken).u8string());
					written.push_back(outputs.back());
				}
				convertSampleRate(path, outputs, sampleRate,
					[&](double fraction)
					{
						job.checkCancelled();
						job.progress(base + (fraction * share), detail);
						job.checkCancelled();
					});
			}
			catch (const JobCancelled&)
			{
				throw;
			}
			catch (const std::exception& problem)
			{
				throw CommandError(problem.what());
			}
			return outputs;
		}

		// Writes the slices of the REX loop at path one after another into a 32-bit float WAV file in folder, adding it
		// to written, and returns the loop as finishImport takes it: its length and slices in ticks.
		Json writeLoop(const fs::path& folder, const std::string& path, std::vector<std::string>& written)
		{
			require(!folder.empty(), "there is no folder to convert " + path + " into: save the project first");
			try
			{
				const RexLoop loop = readRexFile(path);
				std::error_code error;
				fs::create_directories(folder, error);
				require(!error, "can't create " + folder.u8string() + ": " + error.message());
				std::set<std::string> taken = takenNames(folder);
				const std::string name = fs::u8path(path).stem().u8string() + ".wav";
				written.push_back(createFreeFile(folder, fs::u8path(name), taken).u8string());
				WriteOptions options;
				options.sampleFormat = SampleFormat::Float32;
				options.sampleRate = loop.sampleRate;
				options.channels = loop.channels;
				const auto writer = AudioFileWriter::create(written.back(), options);
				writer->write(loop.samples.data(), loop.samples.size() / static_cast<size_t>(loop.channels));
				writer->close();
				Json slices = Json::array();
				for (const RexSlice& slice : loop.slices)
					slices.push_back({{"position", slice.position}, {"offset", slice.offset}, {"length", slice.frames},
						{"mute", slice.muted}});
				return {{"length", loop.length}, {"slices", std::move(slices)}};
			}
			catch (const AudioFileError& problem)
			{
				throw CommandError(problem.what());
			}
		}
	}

	void ProjectModel::registerAudioFileCommands(Engine& engine, Jobs& jobs)
	{
		const Json integer = {{"type", "integer"}};
		const Json boolean = {{"type", "boolean"}};
		const Json ids = {{"type", "array"}, {"items", integer}};
		const Json strings = {{"type", "array"}, {"items", {{"type", "string"}}}};
		Json job = Jobs::schema();
		job["type"] = {"object", "null"};
		const Json jobSchema = Jobs::schema();
		const Json importProperties = {{"type", "object"}, {"additionalProperties", false},
			{"properties",
				{{"files", strings}, {"track", integer}, {"position", integer}, {"oneTrack", boolean},
					{"copy", boolean}, {"convert", boolean}, {"splitChannels", boolean},
					{"nameFormat", {{"type", "string"}, {"enum", {"dash", "underscore", "dot", "space"}}}},
					{"clipsOnly", boolean}, {"lane", {{"type", "integer"}, {"minimum", 0}, {"maximum", 1000}}}}},
			{"required", {"files"}}};
		Json finishProperties = importProperties;
		finishProperties["properties"]["outputs"] = {{"type", "array"}, {"items", strings}};
		finishProperties["properties"]["written"] = boolean;
		finishProperties["properties"]["loops"] = {
			{"type", "array"}, {"items", {{"type", Json::array({"object", "null"})}}}};
		finishProperties["required"] = {"files", "outputs"};
		const Json importResult = {{"type", "object"},
			{"properties", {{"tracks", ids}, {"media", ids}, {"events", ids}, {"job", job}}},
			{"required", {"tracks", "media", "events", "job"}}};

		addControl(engine,
			{"audioFile.import", 3,
				"Imports audio files (WAV, RF64, Wave64, AIFF, FLAC, Ogg Vorbis, MP3, AAC in M4A, MP4 or ADTS files, "
				"the "
				"audio of MOV, MP4 and AVI video files if it is AAC, PCM or MP3, and REX loops) as audio events at "
				"position, in sample frames from the project start (default 0). Each file goes on "
				"an audio track of its own: "
				"the first on track if given (such as the selected track), the others on new audio tracks named "
				"after them, with their channels. A file that the media library tags as drums or effects "
				"(mediaLibrary.setAttributes, its category or subCategory) starts with Global Transpose Independent "
				"(reference manual p. 421). With oneTrack they go one after another on one track: track, or a "
				"new one. lane puts those that go on track on that lane of it, from 0 (default), as event.set does. "
				"copy copies files from outside the project folder into its media folder (see "
				"project.location) as a job, returned in the result as job (null without one) with the result "
				"media.add's copy job has; the media are pointed at the copies as an undo step of its own. MP3, "
				"Ogg Vorbis and AAC files and the audio of video files are always written into the media folder as "
				"32-bit float WAV files (FLAC files stay as they are); in a project without a file, into the folder "
				"its recordings go to. A REX loop (.rx2, .rex, .rcy) becomes a WAV file of its slices there and, "
				"instead of an event, an audio part at the project's tempo with an event for each slice, in events; "
				"on a musical track it follows the tempo. convert and splitChannels leave it as it is. convert "
				"writes files at another sample rate than the project's into the media folder as 32-bit float WAV "
				"files at the project's sample rate, MP3, Ogg Vorbis and AAC files included. splitChannels writes each "
				"channel of a file with several into the media folder as a mono WAV file, named after the file and "
				"its speaker (numbered beyond 8 channels) as nameFormat says: dash (take-L.wav, the default), "
				"underscore (take_L.wav), dot (take.L.wav) or space (take L.wav); each goes on a new mono track of "
				"its own at position, and track and oneTrack only place the files that aren't split. copy, convert "
				"and splitChannels need a saved project. clipsOnly adds the media files and clips to the pool without "
				"tracks or events (the pool's Import Medium). Reads, converts and splits the files as a job, off the "
				"command thread: returns the job at once, job.progress says which file it works on, and job.cancel "
				"stops it. Once the job finishes, the import is one undo step (\"Import audio files\") made of the "
				"media.add, clip.add, track.add and audioEvent.add a client would send, so it emits their events; a "
				"cancelled or failed job changes nothing and removes the files it wrote. job.result is the new tracks, "
				"and per file (per channel when split) the media files and events, in the order of files, and job: the "
				"copy job or null.",
				importProperties, {{"type", "object"}, {"properties", {{"job", jobSchema}}}, {"required", {"job"}}},
				false},
			[this, &jobs](CommandContext& context)
			{
				const Json& parameters = context.parameters();
				const auto files = parameters.at("files").get<std::vector<std::string>>();
				require(!files.empty(), "files must not be empty");
				const bool copy = parameters.value("copy", false);
				const bool convert = parameters.value("convert", false);
				const bool split = parameters.value("splitChannels", false);
				const std::string separator = splitSeparator(parameters.value("nameFormat", std::string("dash")));
				const bool oneTrack = parameters.value("oneTrack", false);
				const bool clipsOnly = parameters.value("clipsOnly", false);
				const ObjectId target = parameters.value("track", ObjectId{0});
				require(
					!clipsOnly || (target == 0 && !oneTrack), "clipsOnly adds no events: leave out track and oneTrack");
				require(
					target != 0 || parameters.value("lane", 0) == 0, "lane needs a track whose lane the files go on");
				const Project& project = this->project();
				if (target != 0)
				{
					const auto track = project.trackById.find(target);
					require(track != project.trackById.end() && track->second.type == TrackType::Audio,
						"track " + std::to_string(target) + " isn't an audio track");
				}
				const auto position = parameters.value("position", time::Samples{0});
				require(position >= 0, "position must not be negative");
				require(!mediaFolder().empty() || (!copy && !convert && !split),
					"save the project first: imported files are copied and converted into its project folder");
				// Where files are converted and split: the media folder, or for a project without one (which only
				// converts MP3, Ogg Vorbis and AAC files) the folder its recordings go to.
				const fs::path writeFolder = this->writeFolder();
				const double sampleRate = project.sampleRate;
				const uint64_t opened = m_openedRevision;
				Json finishParameters = parameters;
				return Json{{"job",
					jobs.start(
						"audioFile.import",
						[files, convert, split, separator, writeFolder, sampleRate, opened,
							finishParameters = std::move(finishParameters)](JobContext& job) mutable
						{
							std::vector<std::string> written; // files the job converted or split
							try
							{
								Json outputs = Json::array();
								Json loops = Json::array(); // per file, null for one that isn't a REX loop
								const double share = 1.0 / static_cast<double>(files.size());
								for (size_t i = 0; i < files.size(); ++i)
								{
									const std::string& path = files[i];
									const std::string detail = fs::u8path(path).filename().u8string();
									const double base = static_cast<double>(i) * share;
									job.checkCancelled();
									job.progress(base, detail);
									job.checkCancelled();
									loops.push_back(nullptr);
									if (isRexFile(path))
									{
										loops.back() = writeLoop(writeFolder, path, written);
										outputs.push_back(Json::array({written.back()}));
										continue;
									}
									const AudioFileInfo info = readInfo(path); // reads the file on the job's thread
									job.checkCancelled();
									const bool converts = convert && info.sampleRate != sampleRate;
									const bool splits = split && info.channels > 1;
									// Compressed files other than FLAC and video files always become WAV files,
									// whatever the options say.
									const bool compressed = info.movie || info.format == AudioFormat::Mp3 ||
										info.format == AudioFormat::OggVorbis || info.format == AudioFormat::Aac;
									std::vector<std::string> paths{path};
									if (converts || splits || compressed)
										paths = convertInto(writeFolder, path, info,
											converts ? sampleRate : info.sampleRate, splits, separator, written, job,
											base, share);
									outputs.push_back(paths);
								}
								job.checkCancelled();
								if (!projectStillOpen(job, opened))
									throw std::runtime_error("another project was opened meanwhile");
								finishParameters["outputs"] = std::move(outputs);
								finishParameters["loops"] = std::move(loops);
								return job.command("audioFile.finishImport", finishParameters);
							}
							catch (...)
							{
								removeFiles(written);
								throw;
							}
						},
						writeFolder)}};
			});
		addEdit(engine,
			{"audioFile.finishImport", 1,
				"Internal import job edit: adds the files an audioFile.import job prepared as one undo step named "
				"Import audio files. outputs has one array of paths per file in files: the file's converted or split "
				"files, or the file itself. loops has the slices of the REX loops among them. written says that the "
				"job wrote the files themselves, as audioCd.import "
				"does. Engine-posted work only; clients use audioFile.import.",
				finishProperties, importResult, false},
			"Import audio files",
			[this, &jobs](Project& project, CommandContext& context)
			{
				require(context.internal(), "only an import job can apply its result");
				return importAudioFiles(project, context, jobs);
			});
		// OMF files write their embedded media files where audioFile.import writes the files it converts.
		registerOmfCommands(*this, engine, [this] { return writeFolder(); });
		// Splitting tracks into mono files and merging them, as splitChannels splits imported files (#169).
		registerMultiChannelCommands(*this, engine);
	}

	Json ProjectModel::importAudioFiles(Project& project, CommandContext& context, Jobs& jobs)
	{
		const Json& parameters = context.parameters();
		const auto files = parameters.at("files").get<std::vector<std::string>>();
		require(!files.empty(), "files must not be empty");
		const Json& outputs = parameters.at("outputs");
		require(outputs.is_array() && outputs.size() == files.size(), "outputs must have one array per file");
		const bool copy = parameters.value("copy", false);
		const bool convert = parameters.value("convert", false);
		const bool split = parameters.value("splitChannels", false);
		const bool oneTrack = parameters.value("oneTrack", false);
		const bool clipsOnly = parameters.value("clipsOnly", false);
		ObjectId target = parameters.value("track", ObjectId{0});
		require(!clipsOnly || (target == 0 && !oneTrack), "clipsOnly adds no events: leave out track and oneTrack");
		// The lane of the given track that its files go on.
		const ObjectId given = target;
		const int lane = parameters.value("lane", 0);
		require(given != 0 || lane == 0, "lane needs a track whose lane the files go on");
		if (target != 0)
		{
			const auto track = project.trackById.find(target);
			require(track != project.trackById.end() && track->second.type == TrackType::Audio,
				"track " + std::to_string(target) + " isn't an audio track");
		}
		const auto position = parameters.value("position", time::Samples{0});
		require(position >= 0, "position must not be negative");
		const fs::path mediaFolder = this->mediaFolder();
		require(!mediaFolder.empty() || (!copy && !convert && !split),
			"save the project first: imported files are copied and converted into its project folder");

		const auto run = [this, &project, &context](const char* command, const Json& commandParameters)
		{ return runEdit(command, project, commandParameters, context); };

		Json tracks = Json::array();
		Json media = Json::array();
		Json events = Json::array();
		std::vector<MediaCopy> copies;
		const std::vector<std::string> independentList = independentMediaFiles(m_settingsDirectory, files);
		const std::set<std::string> independentFiles(independentList.begin(), independentList.end());
		time::Samples next = position; // in the project's sample frames
		for (size_t i = 0; i < files.size(); ++i)
		{
			const std::string& path = files[i];
			// Files the media library tags as drums or effects start Independent (reference manual p. 421).
			const bool independent = independentFiles.count(path) != 0;
			const Json& prepared = outputs.at(i);
			require(prepared.is_array() && !prepared.empty(), "outputs has no files for " + path);
			std::vector<std::string> paths;
			for (const Json& file : prepared)
			{
				require(file.is_string(), "outputs has a path that isn't a string");
				paths.push_back(file.get<std::string>());
			}
			const bool splits = paths.size() > 1;
			// A file used where it is, such as an export made before the last save, is no file that this job wrote.
			if (!parameters.value("written", false) && paths.size() == 1 && paths.front() == path)
				forgetOlderWrittenFile(fs::u8path(path));
			time::Samples length = 0;
			for (const std::string& file : paths)
			{
				const Json added = run("media.add", {{"path", file}}).at("media");
				const auto mediaId = added.at("id").get<ObjectId>();
				media.push_back(mediaId);
				if (copy && file == path && !isInside(file, mediaFolder.parent_path()))
					copies.push_back({mediaId, file, {}, {}});
				Json clipParameters = {{"media", mediaId}};
				if (!splits)
					clipParameters["name"] = fs::u8path(path).stem().u8string(); // not a converted copy's name
				const Json clip = run("clip.add", clipParameters).at("clip");
				// Enable Automatic Hitpoint Detection (editing.automaticHitpointDetection, reference manual
				// p. 1598): the imported file's clip gets its hitpoints detected in a job of its own, as
				// clip.detectHitpoints runs it, but with no undo step of its own — the detected hitpoints are
				// analysis of the clip, which goes with the clip when the import is undone.
				if (automaticHitpointDetection(context))
					startDetectHitpointsJob(*this, jobs, clip.at("id").get<ObjectId>(), false);
				if (clipsOnly)
					continue;

				ObjectId track = splits ? 0 : target; // every channel of a split file on a track of its own
				if (track == 0)
				{
					Json trackParameters = {{"type", "audio"}, {"name", clip.at("name")}};
					if (const int channels = added.at("channels").get<int>(); channels <= g_maxFormatChannels)
						trackParameters["channels"] = channels;
					track = run("track.add", trackParameters).at("track").at("id").get<ObjectId>();
					tracks.push_back(track);
					if (oneTrack && !splits)
						target = track;
				}
				else if (!oneTrack)
				{
					target = 0; // only the first file goes on the given track
				}
				const time::Position at = time::rebase({time::TimeBase::Linear, splits ? position : next},
					project.trackById.at(track).timeBase, project.tempo, project.sampleRate);
				if (parameters.contains("loops") && !parameters.at("loops").at(i).is_null())
				{
					// A REX loop: a part with an event for each slice, at the project's tempo (reference manual p.
					// 364).
					const Json& loop = parameters.at("loops").at(i);
					const time::Ticks start =
						time::rebase(at, time::TimeBase::Musical, project.tempo, project.sampleRate).value;
					const auto place = [&project, &at, start](time::Ticks ticks)
					{
						return time::rebase(
							{time::TimeBase::Musical, start + ticks}, at.base, project.tempo, project.sampleRate)
							.value;
					};
					const int64_t end = place(loop.at("length").get<time::Ticks>());
					const Json part = run("audioPart.add",
						{{"track", track}, {"position", at.value}, {"length", end - at.value},
							{"name", clip.at("name")}, {"lane", track == given ? lane : 0}})
										  .at("part")
										  .at("id");
					for (const Json& slice : loop.at("slices"))
					{
						Json eventParameters = {{"track", track}, {"clip", clip.at("id")}, {"part", part},
							{"position", place(slice.at("position").get<time::Ticks>())},
							{"offset", slice.at("offset")}, {"length", slice.at("length")}, {"mute", slice.at("mute")}};
						if (independent)
							eventParameters["globalTranspose"] = "independent";
						run("audioEvent.add", eventParameters);
					}
					events.push_back(part);
					length =
						time::rebase({at.base, end}, time::TimeBase::Linear, project.tempo, project.sampleRate).value -
						next;
					continue;
				}
				Json eventParameters = {{"track", track}, {"clip", clip.at("id")}, {"position", at.value}};
				if (track == given)
					eventParameters["lane"] = lane;
				if (independent)
					eventParameters["globalTranspose"] = "independent";
				events.push_back(run("audioEvent.add", eventParameters).at("event").at("id"));
				length = std::llround(static_cast<double>(added.at("length").get<time::Samples>()) *
					project.sampleRate / added.at("sampleRate").get<double>());
			}
			if (oneTrack && !splits)
				next += length;
		}

		Json job = nullptr;
		if (!copies.empty())
			job = startMediaCopy(jobs, "audioFile.import", std::move(copies), mediaFolder,
				"Copy imported files into the project", m_openedRevision);
		return {{"tracks", std::move(tracks)}, {"media", std::move(media)}, {"events", std::move(events)},
			{"job", std::move(job)}};
	}
}
