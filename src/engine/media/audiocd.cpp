// SPDX-License-Identifier: GPL-3.0-or-later
// Audio CD import (#479, reference manual pp. 360-363): the chosen tracks, or sections of them, are read from the drive
// into 16-bit stereo WAV files at 44.1 kHz by a job, which then imports them with audioFile.import onto new tracks, as
// one undo step.
#include "engine/media/audiocd.h"

#include "engine/audiofile/audiofile.h"
#include "engine/document/projectmodel.h"
#include "engine/engine.h"
#include "engine/jobs/jobs.h"
#include "engine/media/backup.h"
#include "platform/cd/drive.h"

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <memory>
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

		constexpr int g_sectorsPerRead = 25;
		constexpr int g_secureReads = 8; // reads of a chunk in secure mode, until two in a row agree

		void require(bool condition, const std::string& message)
		{
			if (!condition)
				throw CommandError(message);
		}

		std::shared_ptr<cd::Drive> findDrive(const CdDrives& drives, const std::string& id)
		{
			for (std::shared_ptr<cd::Drive>& drive : drives())
				if (drive->id() == id)
					return std::move(drive);
			throw CommandError("there is no CD drive " + id);
		}

		std::vector<cd::Track> tracksOf(cd::Drive& drive)
		{
			try
			{
				return drive.tracks();
			}
			catch (const std::runtime_error& error)
			{
				throw CommandError(error.what());
			}
		}

		class CdTrackReader final : public AudioFileReader
		{
		public:
			explicit CdTrackReader(CdTrack track) : m_track(std::move(track))
			{
				m_info.sampleFormat = SampleFormat::Int16;
				m_info.sampleRate = cd::g_sampleRate;
				m_info.channels = 2;
				m_info.frames = m_track.track.sectors * cd::g_framesPerSector;
			}

			size_t read(float* buffer, size_t frames) override
			{
				frames = std::min(frames, static_cast<size_t>(m_info.frames - m_position));
				size_t done = 0;
				while (done < frames)
				{
					const int64_t sector = m_position / cd::g_framesPerSector;
					const auto skip = static_cast<size_t>(m_position % cd::g_framesPerSector);
					const auto sectors = static_cast<int>(
						std::min<size_t>(g_sectorsPerRead, ((skip + frames - done - 1) / cd::g_framesPerSector) + 1));
					m_samples.assign(static_cast<size_t>(sectors) * cd::g_framesPerSector * 2, 0);
					try
					{
						m_track.drive->read(m_track.track.start + sector, sectors, m_samples.data());
					}
					catch (const std::runtime_error&)
					{
						m_samples.assign(m_samples.size(), 0); // a scratch: go on after it
					}
					const size_t take = std::min(frames - done, (m_samples.size() / 2) - skip);
					for (size_t i = 0; i < take * 2; ++i)
						buffer[(done * 2) + i] = static_cast<float>(m_samples[(skip * 2) + i]) / 32768.0F;
					done += take;
					m_position += static_cast<int64_t>(take);
				}
				return done;
			}

		protected:
			bool seekTo(time::Samples frame) override
			{
				m_position = frame;
				return true;
			}

		private:
			CdTrack m_track;
			int64_t m_position = 0;
			std::vector<int16_t> m_samples;
		};

		// The name a track's file gets without another: its title in the CD-Text, or Track and its number.
		std::string defaultName(const cd::Track& track)
		{
			if (!track.name.empty())
				return safeFileName(track.name);
			return std::string(track.number < 10 ? "Track 0" : "Track ") + std::to_string(track.number);
		}

		// A section of a CD track to copy into a file.
		struct Copy
		{
			int64_t sector = 0; // the first sector to read
			int64_t skip = 0;   // the frames of the first sector before the section
			int64_t frames = 0;
			std::string name; // the file's, without .wav
		};

		// The disc's audio, from the first sector of its first audio track to the end of its last.
		struct Audio
		{
			int64_t start = 0;
			int64_t end = 0;
		};

		// Reads count sectors of the disc's audio next to the ones from first to end, before them where there are
		// enough, so that the drive's cache no longer holds those: their next reads come from the disc (#2290).
		void readElsewhere(
			cd::Drive& drive, const Audio& audio, int64_t first, int64_t end, int64_t count, JobContext& job)
		{
			std::vector<int16_t> scratch(static_cast<size_t>(g_sectorsPerRead) * cd::g_framesPerSector * 2);
			const auto readFrom = [&](int64_t from, int64_t to)
			{
				for (int64_t sector = from; sector < to && count > 0;)
				{
					job.checkCancelled();
					const auto sectors = static_cast<int>(std::min({int64_t{g_sectorsPerRead}, to - sector, count}));
					sector += sectors;
					count -= sectors;
					try
					{
						drive.read(sector - sectors, sectors, scratch.data());
					}
					catch (const std::runtime_error&)
					{
						count += sectors; // they may not have reached the cache: read further
					}
				}
			};
			readFrom(std::max(audio.start, first - count), first);
			readFrom(end, audio.end);
		}

		// Reads sectors from first into samples, g_sectorsPerRead at a time. In secure mode it reads each of these
		// chunks again until two reads in a row agree, as a damaged or dirty disc reads differently each time, with
		// enough other sectors read in between that the drive can't answer from its cache.
		void readSectors(cd::Drive& drive, const Audio& audio, int64_t first, int64_t sectors,
			std::vector<int16_t>& samples, bool secure, JobContext& job)
		{
			constexpr size_t sectorSamples = size_t{cd::g_framesPerSector} * 2;
			samples.resize(static_cast<size_t>(sectors) * sectorSamples);
			const auto size = [&](int64_t chunk)
			{ return std::min<int64_t>(g_sectorsPerRead, first + sectors - chunk); };
			const auto read = [&](int64_t chunk, int16_t* into)
			{
				job.checkCancelled();
				drive.read(chunk, static_cast<int>(size(chunk)), into);
			};
			const auto at = [&](int64_t chunk)
			{ return samples.data() + (static_cast<size_t>(chunk - first) * sectorSamples); };
			std::vector<int64_t> unsettled; // the chunks' first sectors
			for (int64_t chunk = first; chunk < first + sectors; chunk += g_sectorsPerRead)
			{
				read(chunk, at(chunk));
				unsettled.push_back(chunk);
			}
			if (!secure)
				return;
			std::vector<int16_t> again(size_t{g_sectorsPerRead} * sectorSamples);
			for (int reads = 1; reads < g_secureReads && !unsettled.empty(); ++reads)
			{
				// Between two reads of a chunk come the other unsettled chunks and these: as many as the cache holds.
				int64_t others = drive.cacheSectors();
				for (const int64_t chunk : unsettled)
					others -= size(chunk);
				readElsewhere(drive, audio, first, first + sectors, others + g_sectorsPerRead, job);
				std::vector<int64_t> differing;
				for (const int64_t chunk : unsettled)
				{
					const size_t count = static_cast<size_t>(size(chunk)) * sectorSamples;
					read(chunk, again.data());
					if (!std::equal(again.data(), again.data() + count, at(chunk)))
					{
						std::copy_n(again.data(), count, at(chunk));
						differing.push_back(chunk);
					}
				}
				unsettled.swap(differing);
			}
			if (!unsettled.empty())
				throw std::runtime_error(
					"sector " + std::to_string(unsettled.front()) + " reads differently every time");
		}

		// Lets the drive read as fast as it can again, for the preview and other programs.
		void resetSpeed(cd::Drive& drive)
		{
			try
			{
				drive.setSpeed(0);
			}
			catch (const std::runtime_error&) // NOLINT(bugprone-empty-catch): the drive is gone, and its speed with it
			{
			}
		}

		// Writes the sections into WAV files in folder, adding each file to written as it is made.
		void copyTracks(cd::Drive& drive, const Audio& audio, const std::vector<Copy>& copies, const fs::path& folder,
			bool secure, JobContext& job, std::vector<std::string>& written)
		{
			std::error_code error;
			fs::create_directories(folder, error);
			if (error)
				throw std::runtime_error("can't create " + folder.u8string() + ": " + error.message());
			int64_t total = 0;
			for (const Copy& copy : copies)
				total += copy.frames;
			int64_t done = 0;
			std::set<std::string> taken = takenNames(folder);
			// In secure mode, the first reads of a span this long are out of the cache when the second ones begin.
			const int64_t span = g_sectorsPerRead + (secure ? drive.cacheSectors() : 0);
			std::vector<int16_t> samples;
			std::vector<float> buffer;
			for (const Copy& copy : copies)
			{
				written.push_back(createFreeFile(folder, fs::u8path(copy.name + ".wav"), taken).u8string());
				WriteOptions options;
				options.sampleFormat = SampleFormat::Int16;
				options.sampleRate = cd::g_sampleRate;
				const auto writer = AudioFileWriter::create(written.back(), options);
				int64_t sector = copy.sector;
				int64_t skip = copy.skip;
				for (int64_t left = copy.frames; left > 0;)
				{
					job.checkCancelled();
					job.progress(static_cast<double>(done) / static_cast<double>(total), copy.name);
					const int64_t sectors =
						std::min(span, (skip + left + cd::g_framesPerSector - 1) / cd::g_framesPerSector);
					readSectors(drive, audio, sector, sectors, samples, secure, job);
					const int64_t frames = std::min(left, (sectors * cd::g_framesPerSector) - skip);
					buffer.resize(static_cast<size_t>(frames) * 2);
					for (size_t i = 0; i < buffer.size(); ++i)
						buffer[i] = static_cast<float>(samples[(static_cast<size_t>(skip) * 2) + i]) / 32768.0f;
					writer->write(buffer.data(), static_cast<size_t>(frames));
					sector += sectors;
					skip = 0;
					left -= frames;
					done += frames;
				}
				writer->close();
			}
		}
	}

	CdTrack findCdTrack(const CdDrives& drives, const std::string& drive, int number)
	{
		CdTrack result{findDrive(drives, drive), {}};
		for (const cd::Track& track : tracksOf(*result.drive))
			if (track.number == number)
			{
				result.track = track;
				return result;
			}
		throw CommandError("the CD has no audio track " + std::to_string(number));
	}

	std::unique_ptr<AudioFileReader> openCdTrack(const CdTrack& track)
	{
		return std::make_unique<CdTrackReader>(track);
	}

	void registerAudioCdCommands(Engine& engine, Jobs& jobs, const ProjectModel& project, const CdDrives& drives)
	{
		// Where the tracks are copied without another folder.
		const auto defaultFolder = [&engine, &project]
		{
			return project.file().empty() ? unsavedMediaFolder(engine.settingsDirectory())
										  : mediaFolderFor(fs::u8path(project.file()));
		};
		const Json integer = {{"type", "integer"}};
		const Json text = {{"type", "string"}};
		const Json boolean = {{"type", "boolean"}};
		const Json frames = {{"type", "integer"}, {"minimum", 0}};

		engine.registerCommand(
			{"audioCd.drives", 1,
				"The CD drives there are, by id (such as D: or /dev/sr0); none on macOS yet. folder is where "
				"audioCd.import copies tracks without another folder, empty without one.",
				CommandInfo{}.parameters,
				{{"type", "object"},
					{"properties",
						{{"drives",
							 {{"type", "array"},
								 {"items",
									 {{"type", "object"}, {"properties", {{"id", text}}}, {"required", {"id"}}}}}},
							{"folder", text}}},
					{"required", {"drives", "folder"}}},
				true},
			[&drives, defaultFolder](CommandContext&)
			{
				Json list = Json::array();
				for (const std::shared_ptr<cd::Drive>& drive : drives())
					list.push_back({{"id", drive->id()}});
				return Json{{"drives", std::move(list)}, {"folder", defaultFolder().u8string()}};
			});

		engine.registerCommand({"audioCd.eject", 1, "Opens the tray of drive (an id from audioCd.drives).",
								   {{"type", "object"}, {"additionalProperties", false},
									   {"properties", {{"drive", text}}}, {"required", {"drive"}}},
								   CommandInfo{}.parameters, false},
			[&drives](CommandContext& context)
			{
				try
				{
					findDrive(drives, context.parameters().at("drive").get<std::string>())->eject();
				}
				catch (const std::runtime_error& error)
				{
					throw CommandError(error.what());
				}
				return Json::object();
			});

		engine.registerCommand(
			{"audioCd.tracks", 1,
				"The audio tracks of the CD in drive (an id from audioCd.drives): their numbers, lengths in sample "
				"frames at 44.1 kHz (4 bytes each in the files audioCd.import writes) and names, the titles in the "
				"disc's CD-Text as file names, or empty. Fails without a disc.",
				{{"type", "object"}, {"additionalProperties", false}, {"properties", {{"drive", text}}},
					{"required", {"drive"}}},
				{{"type", "object"},
					{"properties",
						{{"tracks",
							{{"type", "array"},
								{"items",
									{{"type", "object"},
										{"properties", {{"number", integer}, {"length", integer}, {"name", text}}},
										{"required", {"number", "length", "name"}}}}}}}},
					{"required", {"tracks"}}},
				true},
			[&drives](CommandContext& context)
			{
				const auto drive = findDrive(drives, context.parameters().at("drive").get<std::string>());
				Json list = Json::array();
				for (const cd::Track& track : tracksOf(*drive))
					list.push_back({{"number", track.number}, {"length", track.sectors * cd::g_framesPerSector},
						{"name", track.name.empty() ? track.name : safeFileName(track.name)}});
				return Json{{"tracks", std::move(list)}};
			});

		const Json jobSchema = Jobs::schema();
		engine.registerCommand(
			{"audioCd.import", 1,
				"Imports tracks of the CD in drive (an id from audioCd.drives), each from start to end in sample "
				"frames "
				"at 44.1 kHz from the track's start (default: the whole track), as File > Import > Audio CD does. A "
				"job reads them into 16-bit stereo WAV files at 44.1 kHz in folder (default: the project's media "
				"folder, or for a project without a file the folder its recordings go to), named name (default "
				"the track's title in the CD-Text, else Track and its number, two digits) or a free name after it. "
				"speed limits how fast the drive reads, as a multiple of playback (default 0: as fast as it can). "
				"With secure, each chunk is read again "
				"until two reads agree (error checking and correction), and the job fails where they never do. Then it "
				"imports the files with audioFile.import at position, in sample frames from the project start "
				"(default 0), each on a new track, or with clipsOnly into the pool only: one undo step. With "
				"copyOnly it only writes the files, for audioFile.import later. Returns the job at once; its result is "
				"audioFile.import's with the files it wrote. job.cancel stops it, and a job "
				"that doesn't complete removes the files it wrote.",
				{{"type", "object"}, {"additionalProperties", false},
					{"properties",
						{{"drive", text},
							{"tracks",
								{{"type", "array"}, {"minItems", 1},
									{"items",
										{{"type", "object"}, {"additionalProperties", false},
											{"properties",
												{{"number", integer}, {"start", frames}, {"end", frames},
													{"name", text}}},
											{"required", {"number"}}}}}},
							{"folder", text}, {"secure", boolean}, {"position", frames}, {"clipsOnly", boolean},
							{"copyOnly", boolean}, {"speed", {{"type", "integer"}, {"minimum", 0}, {"maximum", 100}}}}},
					{"required", {"drive", "tracks"}}},
				{{"type", "object"}, {"properties", {{"job", jobSchema}}}, {"required", {"job"}}}, false},
			[&jobs, &project, &drives, defaultFolder](CommandContext& context)
			{
				const Json& parameters = context.parameters();
				auto drive = findDrive(drives, parameters.at("drive").get<std::string>());
				const std::vector<cd::Track> onDisc = tracksOf(*drive);
				const Audio audio =
					onDisc.empty() ? Audio{} : Audio{onDisc.front().start, onDisc.back().start + onDisc.back().sectors};
				std::vector<Copy> copies;
				for (const Json& chosen : parameters.at("tracks"))
				{
					const int number = chosen.at("number").get<int>();
					const auto track = std::find_if(onDisc.begin(), onDisc.end(),
						[number](const cd::Track& entry) { return entry.number == number; });
					require(track != onDisc.end(), "the CD has no audio track " + std::to_string(number));
					const int64_t length = track->sectors * cd::g_framesPerSector;
					const int64_t start = chosen.value("start", int64_t{0});
					const int64_t end = chosen.value("end", length);
					require(start < end && end <= length,
						"track " + std::to_string(number) + " has " + std::to_string(length) +
							" frames: start must come before end, and end can't be after it");
					std::string name = chosen.value("name", defaultName(*track));
					const std::string problem = fileNameProblem(name);
					require(problem.empty(), problem);
					copies.push_back({track->start + (start / cd::g_framesPerSector), start % cd::g_framesPerSector,
						end - start, std::move(name)});
				}
				const fs::path folder = parameters.contains("folder")
					? fs::u8path(parameters.at("folder").get<std::string>())
					: defaultFolder();
				require(!folder.empty(), "there is no folder to copy the tracks into: give one, or save the project");
				Json import = {{"position", parameters.value("position", int64_t{0})},
					{"clipsOnly", parameters.value("clipsOnly", false)}};
				return Json{{"job",
					jobs.start(
						"audioCd.import",
						[drive = std::move(drive), audio, copies = std::move(copies), folder,
							secure = parameters.value("secure", false), speed = parameters.value("speed", 0),
							copyOnly = parameters.value("copyOnly", false), import = std::move(import),
							revision = project.openedRevision()](JobContext& job) mutable
						{
							std::vector<std::string> written;
							try
							{
								drive->setSpeed(speed);
								copyTracks(*drive, audio, copies, folder, secure, job, written);
								resetSpeed(*drive);
								if (copyOnly)
									return Json{{"files", written}};
								if (!projectStillOpen(job, revision))
									throw std::runtime_error("another project was opened meanwhile");
								import["files"] = written;
								Json outputs = Json::array();
								for (const std::string& file : written)
									outputs.push_back(Json::array({file}));
								import["outputs"] = std::move(outputs);
								import["written"] = true; // the files are new, also those written before a save
								Json result = job.command("audioFile.finishImport", import);
								result["files"] = written;
								return result;
							}
							catch (...)
							{
								resetSpeed(*drive);
								removeFiles(written);
								throw;
							}
						},
						folder)}};
			});
	}
}
