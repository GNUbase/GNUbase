// SPDX-License-Identifier: GPL-3.0-or-later
#include "engine/media/backup.h"

#include "engine/audiofile/audiofile.h"
#include "engine/audiofile/file.h"
#include "engine/dawproject/dawproject.h"
#include "engine/document/offlineprocessing.h"
#include "engine/engine.h"
#include "engine/jobs/jobs.h"
#include "platform/log.h"
#include "platform/text.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <fstream>
#include <functional>
#include <map>
#include <memory>
#include <numeric>
#include <optional>
#include <set>
#include <stdexcept>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace gnubase::engine
{
	namespace
	{
		namespace fs = std::filesystem;

		// Characters that file names can't have on at least one platform.
		constexpr std::string_view g_reservedCharacters = "<>:\"/\\|?*";

		constexpr size_t g_copyChunk = size_t{1} << 20;     // bytes
		constexpr size_t g_minimizeChunk = size_t{1} << 15; // sample frames

		fs::path pathOf(const std::string& utf8)
		{
			return fs::u8path(utf8);
		}

		// Whether Windows keeps name for a device: CON, PRN, AUX, NUL, COM0 to COM9 and LPT0 to LPT9, also with a
		// superscript 1, 2 or 3, in any case. Before Windows 11 they are devices with an extension too, and with spaces
		// before it ("nul.mix", "CON .x"), so a project file named so would be one there.
		bool isDeviceName(const std::string& name)
		{
			std::string device = name.substr(0, name.find('.'));
			while (!device.empty() && device.back() == ' ')
				device.pop_back();
			device = foldedName(fs::u8path(device));
			if (device == "con" || device == "prn" || device == "aux" || device == "nul")
				return true;
			if (device.compare(0, 3, "com") != 0 && device.compare(0, 3, "lpt") != 0)
				return false;
			const std::string number = device.substr(3);
			return (number.size() == 1 && number[0] >= '0' && number[0] <= '9') || number == "\xC2\xB9" ||
				number == "\xC2\xB2" || number == "\xC2\xB3";
		}

		fs::path numbered(const fs::path& name, int number)
		{
			if (number == 1)
				return name;
			return fs::u8path(name.stem().u8string() + "-" + std::to_string(number) + name.extension().u8string());
		}

		// Creates the file if it isn't there; false if it is. Throws std::runtime_error.
		bool createExclusively(const fs::path& file)
		{
			if (detail::openFile(file.u8string(), "wbx"))
				return true;
			const std::string problem = detail::lastError();
			std::error_code error;
			if (fs::exists(file, error))
				return false;
			throw std::runtime_error("can't create " + file.u8string() + ": " + problem);
		}

		// Copies a file in chunks, so that a job can report progress and stop in between. Throws std::runtime_error.
		void copyFile(const fs::path& from, const fs::path& to, const std::function<void(size_t)>& copied)
		{
			// Opened as the readers open files, so that the file can be replaced or deleted while the backup reads
			// it, on Windows too: these are project files that the user or another program
			// may move while the job runs; the copy reads the old file to its end (#963).
			const detail::File input = detail::openFile(from.u8string(), "rb");
			if (!input)
				throw std::runtime_error("can't read " + from.u8string());
			std::ofstream output(to, std::ios::binary | std::ios::trunc); // made for this copy by createFreeFile
			if (!output)
				throw std::runtime_error("can't create " + to.u8string());
			std::vector<char> buffer(g_copyChunk);
			for (;;)
			{
				const size_t count = std::fread(buffer.data(), 1, buffer.size(), input.get());
				if (count == 0)
					break;
				if (!output.write(buffer.data(), static_cast<std::streamsize>(count)))
					throw std::runtime_error("can't write " + to.u8string());
				copied(count);
			}
			if (std::ferror(input.get()) != 0)
				throw std::runtime_error("can't read " + from.u8string());
			output.close();
			if (!output)
				throw std::runtime_error("can't write " + to.u8string());
			noteWrittenFile(to);
		}

		// A range of sample frames in a file, and where it starts in the minimized file.
		struct Range
		{
			time::Samples start = 0;
			time::Samples end = 0;
			time::Samples target = 0;
		};

		// Playback resamples a file at another rate than the project's on a grid that starts at the file's first
		// frame: every step frames of the file fall on a whole frame of the project. A file moved by a multiple of
		// step plays the same samples; moved by anything else, it plays them a different fraction of a frame later.
		time::Samples resamplingStep(double fileRate, double projectRate)
		{
			const auto from = std::llround(fileRate);
			const auto to = std::llround(projectRate);
			if (from <= 0 || to <= 0 || from == to || static_cast<double>(from) != fileRate ||
				static_cast<double>(to) != projectRate)
				return 1;
			return from / std::gcd(from, to);
		}

		// The ranges of a media file that its audio events play, each with handles before and after, merged where
		// they overlap or touch. Every range starts, and every one but the last ends, on a multiple of step, so that
		// the frames keep their place on the resampling grid. Empty if an event starts beyond the end of the file,
		// which can't be mapped.
		std::vector<Range> usedRanges(
			const Project& project, ObjectId media, time::Samples frames, time::Samples handle, time::Samples step)
		{
			std::vector<Range> ranges;
			bool unmapped = false;
			forEveryAudioEvent(project,
				[&](const AudioEvent& event)
				{
					if (unmapped || project.clips.at(event.clip).media != media)
						return;
					if (event.offset >= frames)
					{
						unmapped = true;
						return;
					}
					const time::Samples start = std::max<time::Samples>(0, event.offset - handle);
					const time::Samples end = event.offset + event.length + handle;
					ranges.push_back({start - (start % step), std::min(frames, (end + step - 1) / step * step), 0});
				});
			if (unmapped)
				return {};
			std::sort(ranges.begin(), ranges.end(), [](const Range& a, const Range& b) { return a.start < b.start; });
			std::vector<Range> merged;
			for (const Range& range : ranges)
				if (!merged.empty() && range.start <= merged.back().end)
					merged.back().end = std::max(merged.back().end, range.end);
				else
					merged.push_back(range);
			time::Samples target = 0;
			for (Range& range : merged)
			{
				range.target = target;
				target += range.end - range.start;
			}
			return merged;
		}

		// Whether a minimized file keeps what matters of the source: every sample, read as 32-bit float, and the
		// metadata that refers to its frames. 32-bit integers and 64-bit floats don't fit into a float, and a Broadcast
		// Wave time reference counts from the first frame, which minimizing moves; such files are copied whole.
		bool canMinimize(const AudioFileInfo& info)
		{
			return info.sampleFormat != SampleFormat::Int32 && info.sampleFormat != SampleFormat::Float64 &&
				!info.broadcast;
		}

		// The format of a minimized file: the source's where GNUbase writes it and the samples survive unchanged
		// (16 and 24 bits; 32-bit float WAV), otherwise 32-bit float WAV, which holds every sample as it is read.
		WriteOptions minimizedFormat(const AudioFileInfo& info)
		{
			WriteOptions options;
			options.sampleRate = info.sampleRate;
			options.channels = info.channels;
			const bool integer = info.sampleFormat == SampleFormat::Int16 || info.sampleFormat == SampleFormat::Int24;
			const bool writable =
				info.format == AudioFormat::Wav || info.format == AudioFormat::Aiff || info.format == AudioFormat::Flac;
			if (writable && integer)
			{
				options.format = info.format;
				options.sampleFormat = info.sampleFormat;
			}
			else
			{
				options.format = AudioFormat::Wav;
				options.sampleFormat = SampleFormat::Float32;
			}
			return options;
		}

		fs::path minimizedName(const fs::path& source, const AudioFileInfo& info, const WriteOptions& options)
		{
			if (options.format == info.format && source.has_extension())
				return source.filename();
			return fs::u8path(source.stem().u8string() + ".wav");
		}

		// Writes the ranges of the reader's file one after the other.
		void writeRanges(AudioFileReader& reader, const std::vector<Range>& ranges, const fs::path& target,
			const WriteOptions& options, const std::function<void(size_t)>& written)
		{
			const auto writer = AudioFileWriter::create(target.u8string(), options);
			const auto channels = static_cast<size_t>(options.channels);
			std::vector<float> buffer(g_minimizeChunk * channels);
			for (const Range& range : ranges)
			{
				reader.seek(range.start);
				for (time::Samples position = range.start; position < range.end;)
				{
					const auto wanted =
						static_cast<size_t>(std::min<time::Samples>(range.end - position, g_minimizeChunk));
					const size_t read = reader.read(buffer.data(), wanted);
					if (read < wanted)
						std::fill(buffer.begin() + static_cast<std::ptrdiff_t>(read * channels),
							buffer.begin() + static_cast<std::ptrdiff_t>(wanted * channels), 0.0f);
					writer->write(buffer.data(), wanted);
					position += static_cast<time::Samples>(wanted);
					written(wanted * channels * sizeof(float));
				}
			}
			writer->close();
		}

		void removeUnused(Project& project)
		{
			std::set<ObjectId> usedClips;
			forEveryAudioEvent(project, [&usedClips](const AudioEvent& event) { usedClips.insert(event.clip); });
			forEverySamplerClip(project, [&usedClips](ObjectId clip) { usedClips.insert(clip); });
			std::set<ObjectId> usedMedia;
			for (auto clip = project.clips.begin(); clip != project.clips.end();)
			{
				if (usedClips.count(clip->first) == 0)
				{
					clip = project.clips.erase(clip);
					continue;
				}
				usedMedia.insert(clip->second.media);
				if (clip->second.sourceMedia != 0)
					usedMedia.insert(clip->second.sourceMedia);
				for (const ObjectId id : offlineMediaIds(clip->second.processes))
					usedMedia.insert(id);
				++clip;
			}
			for (auto media = project.media.begin(); media != project.media.end();)
				if (usedMedia.count(media->first) == 0)
					media = project.media.erase(media);
				else
					++media;
		}

		// Whether minimizing can cut a media file down to what its audio events play: they play some of it, and no
		// sampler track does (#180), since a sampler's start, end and loop are shares of the whole file.
		bool minimizable(const Project& project, ObjectId media)
		{
			// What offline processing renders is cut by its source's length, and a source is rendered from whole
			// (#141).
			for (const auto& [id, clip] : project.clips)
				if ((clip.media == media && !clip.processes.empty()) || clip.sourceMedia == media)
					return false;
			bool events = false;
			forEveryAudioEvent(project,
				[&](const AudioEvent& event) { events = events || project.clips.at(event.clip).media == media; });
			bool sampled = false;
			forEverySamplerClip(
				project, [&](ObjectId clip) { sampled = sampled || project.clips.at(clip).media == media; });
			return events && !sampled;
		}

		// A file or folder in the project's Mixdown folder (BackupOptions::mixdownFolder).
		struct Mixdown
		{
			fs::path relative;
			bool folder = false;
			std::uintmax_t bytes = 0;
		};

		// Lists what is in listed, a folder in the Mixdown folder root, into mixdowns, with the folders in it and what
		// they hold, but not skipped, the backup's own folder, nor links to folders. A folder that can't be listed goes
		// into missing as {path, folder: true} and is left out with what it holds, also the folders in it that went
		// into missing before its listing failed; false if that is listed.
		bool listMixdowns(const fs::path& root, const fs::path& listed, const fs::path& skipped,
			std::vector<Mixdown>& mixdowns, Json& missing)
		{
			const size_t reported = missing.size();
			std::error_code error;
			for (auto entry = fs::directory_iterator(listed, error); !error && entry != fs::directory_iterator();
				entry.increment(error))
			{
				const fs::path& path = entry->path();
				std::error_code ignored;
				if (isInside(path.u8string(), skipped) || fs::equivalent(path, skipped, ignored))
					continue;
				if (entry->is_directory(ignored))
				{
					// A link to a folder isn't followed: one to a folder above it would copy that again and again.
					if (!fs::is_directory(entry->symlink_status(ignored)))
						continue;
					const auto at = static_cast<std::ptrdiff_t>(mixdowns.size());
					mixdowns.push_back({path.lexically_relative(root), true, 0});
					if (!listMixdowns(root, path, skipped, mixdowns, missing))
						mixdowns.erase(mixdowns.begin() + at, mixdowns.end());
				}
				else if (entry->is_regular_file(ignored))
				{
					const std::uintmax_t bytes = entry->file_size(ignored);
					mixdowns.push_back({path.lexically_relative(root), false, ignored ? 0 : bytes});
				}
			}
			if (error)
			{
				missing.erase(missing.begin() + static_cast<std::ptrdiff_t>(reported), missing.end());
				missing.push_back({{"path", listed.u8string()}, {"folder", true}});
			}
			return !error;
		}

		// Removes what a backup wrote if it doesn't complete.
		class Cleanup
		{
		public:
			Cleanup(fs::path folder, bool createdFolder)
				: m_folder(std::move(folder)), m_audio(m_folder / "Audio"), m_freeze(m_folder / "Freeze"),
				  m_pictures(m_folder / "Track Pictures"), m_createdFolder(createdFolder)
			{
			}

			~Cleanup()
			{
				if (m_done)
					return;
				std::error_code ignored;
				for (const fs::path& file : m_files)
					fs::remove(file, ignored);
				for (auto made = m_folders.rbegin(); made != m_folders.rend(); ++made)
					fs::remove(*made, ignored); // the innermost first
				fs::remove(m_audio, ignored);   // only if it's empty
				fs::remove(m_freeze, ignored);
				fs::remove(m_pictures, ignored);
				if (m_createdFolder)
					fs::remove(m_folder, ignored);
			}

			Cleanup(const Cleanup&) = delete;
			Cleanup& operator=(const Cleanup&) = delete;

			void add(fs::path file) { m_files.push_back(std::move(file)); }
			void done() { m_done = true; }

			// Creates the folder and those it is in that don't exist yet, which go again if the backup doesn't
			// complete. Throws std::runtime_error.
			void createFolders(const fs::path& folder)
			{
				std::error_code error;
				if (fs::is_directory(folder, error))
					return;
				if (folder.has_relative_path())
					createFolders(folder.parent_path());
				fs::create_directory(folder, error);
				if (error)
					throw std::runtime_error("can't create " + folder.u8string() + ": " + error.message());
				m_folders.push_back(folder);
			}

			// Creates a folder named name in folder, which exists, or else under the first free numbered name, as
			// createFreeFile, and adds its name to taken. It goes again if the backup doesn't complete. Throws
			// std::runtime_error.
			fs::path createFreeFolder(const fs::path& folder, const fs::path& name, std::set<std::string>& taken)
			{
				for (int number = 1;; ++number)
				{
					const fs::path candidate = numbered(name, number);
					std::error_code error;
					if (taken.count(foldedName(candidate)) != 0 || fs::exists(folder / candidate, error))
						continue;
					fs::create_directory(folder / candidate, error);
					if (error)
						throw std::runtime_error(
							"can't create " + (folder / candidate).u8string() + ": " + error.message());
					taken.insert(foldedName(candidate));
					m_folders.push_back(folder / candidate);
					return folder / candidate;
				}
			}

		private:
			fs::path m_folder;
			fs::path m_audio;
			fs::path m_freeze;
			fs::path m_pictures;
			bool m_createdFolder = false;
			std::vector<fs::path> m_files;
			std::vector<fs::path> m_folders; // that it made, outermost first
			bool m_done = false;
		};
	}

	fs::path unsavedMediaFolder(const fs::path& settingsDirectory)
	{
		if (!settingsDirectory.empty())
			return settingsDirectory / "Recordings";
		std::error_code error;
		const fs::path temporary = fs::temp_directory_path(error);
		return error ? fs::path() : temporary / "GNUbase Recordings";
	}

	std::string foldedName(const fs::path& name)
	{
		return text::asciiLower(name.u8string());
	}

	std::string fileKey(const fs::path& file)
	{
		std::error_code error;
		return foldedName(fs::absolute(file, error).lexically_normal());
	}

	bool isInside(const std::string& file, const fs::path& folder)
	{
		std::error_code error;
		const fs::path absoluteFile = fs::absolute(pathOf(file), error).lexically_normal();
		const fs::path absoluteFolder = fs::absolute(folder, error).lexically_normal();
		if (error)
			return false;
		const fs::path relative = absoluteFile.lexically_relative(absoluteFolder);
		return !relative.empty() && *relative.begin() != fs::path("..") && relative != fs::path(".");
	}

	std::set<std::string> takenNames(const fs::path& folder)
	{
		// One listing instead of a failed create for every file of that name: a folder can hold thousands of
		// recordings, and a recording's input waits for its files meanwhile.
		std::set<std::string> taken;
		std::error_code error;
		for (fs::directory_iterator entry(folder, error), end; !error && entry != end; entry.increment(error))
		{
			std::string name;
			try
			{
				name = foldedName(entry->path().filename());
			}
			catch (const std::system_error&)
			{
				continue; // not valid UTF-16 (Windows): no name made here can match it
			}
			taken.insert(std::move(name));
		}
		return taken;
	}

	fs::path createFreeFile(const fs::path& folder, const fs::path& name, std::set<std::string>& taken)
	{
		for (int number = 1;; ++number)
		{
			const fs::path candidate = numbered(name, number);
			if (taken.count(foldedName(candidate)) == 0 && createExclusively(folder / candidate))
			{
				taken.insert(foldedName(candidate));
				return folder / candidate;
			}
		}
	}

	fs::path createFreeFile(const fs::path& folder, const fs::path& name)
	{
		std::set<std::string> taken = takenNames(folder);
		return createFreeFile(folder, name, taken);
	}

	void removeFiles(const std::vector<std::string>& files)
	{
		std::error_code ignored;
		for (const std::string& file : files)
			fs::remove(pathOf(file), ignored);
	}

	void copyMedia(std::vector<MediaCopy>& files, const fs::path& folder, JobContext& job)
	{
		// How much there is to do, in bytes; 0 for a file that can't be read.
		std::vector<std::uintmax_t> sizes;
		sizes.reserve(files.size());
		std::vector<bool> readable;
		readable.reserve(files.size());
		std::uintmax_t total = 1;
		for (MediaCopy& file : files)
		{
			file.to.clear();
			const fs::path source = pathOf(file.from);
			std::error_code error;
			// Opened as the readers open files, so that the file can be replaced or deleted while it is read, on
			// Windows too (#963).
			const detail::File input = detail::openFile(source.u8string(), "rb");
			readable.push_back(input && fs::is_regular_file(source, error));
			int64_t size = 0;
			if (readable.back() && detail::seekFile(input.get(), 0, SEEK_END))
				size = detail::tellFile(input.get());
			sizes.push_back(size > 0 ? static_cast<std::uintmax_t>(size) : 0);
			total += sizes.back();
		}

		std::vector<std::string> made;
		try
		{
			// Media go into folder, freeze files and pictures into their own folders next to it; each is listed once.
			std::map<fs::path, std::set<std::string>> taken;
			const auto folderOf = [&folder, &taken](const MediaCopy& file)
			{
				fs::path target =
					file.tracks.empty() ? folder : folder.parent_path() / (file.picture ? "Track Pictures" : "Freeze");
				if (taken.count(target) == 0)
				{
					std::error_code error;
					fs::create_directories(target, error);
					if (error)
						throw std::runtime_error("can't create " + target.u8string() + ": " + error.message());
					taken[target] = takenNames(target);
				}
				return target;
			};
			std::uintmax_t finished = 0; // bytes of the files done
			for (size_t i = 0; i < files.size(); ++i)
			{
				job.checkCancelled();
				MediaCopy& file = files[i];
				if (readable[i])
				{
					const fs::path source = pathOf(file.from);
					const std::string detail = source.filename().u8string();
					job.progress(static_cast<double>(finished) / static_cast<double>(total), detail);
					const fs::path into = folderOf(file);
					const fs::path target = createFreeFile(into, source.filename(), taken[into]);
					made.push_back(target.u8string());
					std::uintmax_t done = finished;
					copyFile(source, target,
						[&](size_t bytes)
						{
							done += bytes;
							job.checkCancelled();
							job.progress(static_cast<double>(done) / static_cast<double>(total), detail);
						});
					file.to = target.u8string();
				}
				finished += sizes[i];
			}
		}
		catch (...)
		{
			removeFiles(made);
			throw;
		}
	}

	Json startMediaCopy(Jobs& jobs, std::string kind, std::vector<MediaCopy> files, std::filesystem::path folder,
		std::string action, uint64_t project, bool save)
	{
		return jobs.start(std::move(kind),
			[files = std::move(files), folder = std::move(folder), action = std::move(action), project, save](
				JobContext& job) mutable
			{
				copyMedia(files, folder, job);
				// Saved under another name in another folder meanwhile, the project gets its copies in that folder: the
				// earlier ones go, and the files are copied again, but not those inside it (#2001). A save
				// between the last look and the relink below still leaves the copies in the earlier folder.
				const auto mediaFolderNow = [&job, project]
				{
					if (!projectStillOpen(job, project))
						return fs::path();
					const Json now = job.command("project.location", Json::object()).at("mediaFolder");
					return now.is_string() ? pathOf(now.get<std::string>()) : fs::path();
				};
				const auto copies = [&files]
				{
					std::vector<std::string> paths;
					for (const MediaCopy& file : files)
						if (!file.to.empty())
							paths.push_back(file.to);
					return paths;
				};
				try
				{
					for (fs::path now = mediaFolderNow(); !now.empty() && now != folder; now = mediaFolderNow())
					{
						removeFiles(copies());
						files.erase(std::remove_if(files.begin(), files.end(), [&now](const MediaCopy& file)
										{ return isInside(file.from, now.parent_path()); }),
							files.end());
						folder = now;
						copyMedia(files, folder, job);
					}
				}
				catch (...)
				{
					// The engine stopped while it looked, for one: the copies go, as below.
					removeFiles(copies());
					throw;
				}
				// Media, freeze files and pictures are relinked by their guarded commands, in one undo step.
				Json relink = Json::array();
				Json relinkFreezes = Json::array();
				Json relinkPictures = Json::array();
				Json missing = Json::array();
				std::vector<std::string> made;
				// An entry of the result for file: its media file, or the tracks that use it.
				const auto resultEntry = [](const MediaCopy& file, Json fields)
				{
					if (file.tracks.empty())
						fields["media"] = file.media;
					else
						fields["tracks"] = file.tracks;
					if (file.picture)
						fields["picture"] = true;
					return fields;
				};
				for (const MediaCopy& file : files)
				{
					if (file.to.empty())
					{
						missing.push_back(resultEntry(file, {{"path", file.from}}));
						continue;
					}
					if (file.tracks.empty())
						relink.push_back({{"media", file.media}, {"from", file.from}, {"path", file.to}});
					for (const ObjectId track : file.tracks)
						(file.picture ? relinkPictures : relinkFreezes)
							.push_back({{"track", track}, {"from", file.from}, {"path", file.to}});
					made.push_back(file.to);
				}

				std::set<ObjectId> skipped;         // media
				std::set<ObjectId> skippedTracks;   // frozen tracks
				std::set<ObjectId> skippedPictures; // tracks whose pictures changed
				try
				{
					job.checkCancelled();
					Json commands = Json::array();
					if (!relink.empty())
						commands.push_back(
							{{"command", "media.relink"}, {"parameters", {{"files", relink}, {"project", project}}}});
					if (!relinkFreezes.empty())
						commands.push_back({{"command", "track.relinkFreeze"},
							{"parameters", {{"files", relinkFreezes}, {"project", project}}}});
					if (!relinkPictures.empty())
						commands.push_back({{"command", "track.relinkPicture"},
							{"parameters", {{"files", relinkPictures}, {"project", project}}}});
					if (!commands.empty() && !projectStillOpen(job, project))
					{
						for (const Json& entry : relink)
							skipped.insert(entry.at("media").get<ObjectId>());
						for (const Json& entry : relinkFreezes)
							skippedTracks.insert(entry.at("track").get<ObjectId>());
						for (const Json& entry : relinkPictures)
							skippedPictures.insert(entry.at("track").get<ObjectId>());
					}
					else if (!commands.empty())
					{
						const Json result =
							job.command("history.transaction", {{"description", action}, {"commands", commands}});
						for (size_t i = 0; i < commands.size(); ++i)
						{
							const std::string command = commands.at(i).at("command").get<std::string>();
							for (const Json& id : result.at("results").at(i).at("skipped"))
							{
								if (command == "media.relink")
									skipped.insert(id.get<ObjectId>());
								else if (command == "track.relinkPicture")
									skippedPictures.insert(id.get<ObjectId>());
								else
									skippedTracks.insert(id.get<ObjectId>());
							}
						}
					}
				}
				catch (...)
				{
					removeFiles(made);
					throw;
				}

				// The project file that the save wrote. Not saved over since, it refers to all of the copies.
				bool saved = false;
				if (save && !made.empty())
				{
					Json fromTo = Json::array();
					for (const MediaCopy& file : files)
						if (!file.to.empty())
							fromTo.push_back({{"from", file.from}, {"to", file.to}});
					try
					{
						saved = job.command("project.saveCopies", {{"files", std::move(fromTo)}, {"project", project}})
									.at("saved")
									.get<bool>();
					}
					catch (const CommandError& error)
					{
						// The file refers to the originals, which stay, until the next save.
						logging::warning("The project file isn't pointed at the copies: {}", error.what());
					}
				}

				// A track file's copy is used if one of its tracks still uses it.
				Json copied = Json::array();
				Json changed = Json::array();
				std::set<ObjectId> changedTracks;
				std::vector<std::string> unused;
				for (const MediaCopy& file : files)
				{
					if (file.to.empty())
						continue;
					// The tracks that play the copy now.
					MediaCopy relinked = file;
					relinked.tracks.clear();
					for (const ObjectId track : file.tracks)
					{
						if ((file.picture ? skippedPictures : skippedTracks).count(track) != 0)
							changedTracks.insert(track);
						else
							relinked.tracks.push_back(track);
					}
					const bool used = file.tracks.empty() ? skipped.count(file.media) == 0 : !relinked.tracks.empty();
					if (!used)
					{
						if (file.tracks.empty())
							changed.push_back(file.media);
						if (!saved)
							unused.push_back(file.to);
						continue;
					}
					copied.push_back(resultEntry(relinked, {{"from", file.from}, {"to", file.to}}));
				}
				removeFiles(unused);
				return Json{{"copied", std::move(copied)}, {"missing", std::move(missing)},
					{"changed", std::move(changed)}, {"changedTracks", std::move(changedTracks)}};
			});
	}

	void addFreezeCopies(const Project& project, const fs::path& folder, bool inside, std::vector<MediaCopy>& files)
	{
		std::map<std::string, std::vector<ObjectId>> tracks; // freeze file -> the tracks that play it, by id
		for (const auto& [id, track] : project.trackById)
			if (track.frozen && isInside(track.frozen->path, folder) == inside)
				tracks[track.frozen->path].push_back(id);
		for (auto& [path, ids] : tracks)
			files.push_back({0, path, {}, std::move(ids)});
	}

	void addPictureCopies(const Project& project, const fs::path& folder, bool inside, std::vector<MediaCopy>& files)
	{
		std::map<std::string, std::vector<ObjectId>> tracks;
		for (const auto& [id, track] : project.trackById)
			if (!track.picture.empty() && isInside(track.picture, folder) == inside)
				tracks[track.picture].push_back(id);
		for (auto& [path, ids] : tracks)
			files.push_back({0, path, {}, std::move(ids), true});
	}

	bool projectStillOpen(JobContext& job, uint64_t project)
	{
		return job.command("project.revision", Json::object()).at("project").get<uint64_t>() == project;
	}

	std::string fileNameProblem(const std::string& name)
	{
		std::string problem = pathNameProblem(name);
		if (!problem.empty())
			return problem;
		if (isDeviceName(name))
			return "the name can't be " + name + ", which Windows keeps for a device";
		return {};
	}

	std::string pathNameProblem(const std::string& name)
	{
		if (name.empty())
			return "the name must not be empty";
		if (name == "." || name == "..")
			return "the name can't be " + name;
		for (const char c : name)
			if (g_reservedCharacters.find(c) != std::string_view::npos || static_cast<unsigned char>(c) < 0x20)
				return "the name can't contain " + std::string(1, c) + ", which file names can't have";
		if (name.back() == ' ' || name.back() == '.')
			return "the name can't end with a space or a dot";
		return {};
	}

	std::string safeFileName(const std::string& name)
	{
		std::string safe = name;
		for (char& c : safe)
			if (g_reservedCharacters.find(c) != std::string_view::npos || static_cast<unsigned char>(c) < 0x20)
				c = '_';
		while (!safe.empty() && (safe.back() == ' ' || safe.back() == '.'))
			safe.pop_back();
		if (safe.empty())
			return "Untitled";
		return isDeviceName(safe) ? "_" + safe : safe;
	}

	std::string projectFileStem(const fs::path& file)
	{
		constexpr std::string_view extension = ".dawproject";
		std::string name = file.filename().u8string();
		while (!name.empty() && (name.back() == ' ' || name.back() == '.'))
			name.pop_back();
		// Compared byte by byte: the bytes where the extension would be may begin inside a character, which isn't a
		// path that Windows can convert.
		const auto sameLetter = [](char a, char b)
		{ return std::tolower(static_cast<unsigned char>(a)) == std::tolower(static_cast<unsigned char>(b)); };
		if (name.size() > extension.size() &&
			std::equal(extension.begin(), extension.end(), name.end() - static_cast<std::ptrdiff_t>(extension.size()),
				sameLetter))
			name.resize(name.size() - extension.size());
		return name.empty() ? "Untitled" : name;
	}

	fs::path extractedMediaFolderFor(const fs::path& projectFile)
	{
		return projectFile.parent_path() / fs::u8path(projectFileStem(projectFile) + " media");
	}

	Json backupProject(Project project, const BackupOptions& options, JobContext& job)
	{
		const fs::path folder = fs::absolute(pathOf(options.folder));
		const fs::path audio = folder / "Audio";
		std::error_code error;
		Cleanup cleanup(folder, !fs::exists(folder, error));
		fs::create_directories(folder, error);
		if (error)
			throw std::runtime_error("can't create " + folder.u8string() + ": " + error.message());

		if (options.removeUnused)
			removeUnused(project);

		// How much there is to do, in bytes read: whole files, or the used ranges as float samples.
		struct Plan
		{
			ObjectId media = 0;
			bool minimize = false;
			std::uintmax_t bytes = 0;
		};
		std::vector<Plan> plans;
		std::uintmax_t total = 1;
		const std::set<ObjectId> superseded = project.supersededMedia(); // left out of the backup's file (#2831)
		for (const auto& [id, media] : project.media)
		{
			if (superseded.count(id) != 0)
				continue;
			Plan plan{id, options.minimize && minimizable(project, id), 0};
			if (plan.minimize)
			{
				const auto handle = static_cast<time::Samples>(std::llround(options.handles * media.sampleRate));
				const time::Samples step = resamplingStep(media.sampleRate, project.sampleRate);
				for (const Range& range : usedRanges(project, id, media.length, handle, step))
					plan.bytes += static_cast<std::uintmax_t>(range.end - range.start) *
						static_cast<std::uintmax_t>(media.channels) * sizeof(float);
			}
			else
			{
				// The estimate asks the file system rather than opening the file: it mustn't hold a handle in a
				// media file the project may be playing, not even briefly (#963).
				std::error_code sizeError;
				const auto size = fs::file_size(pathOf(media.path), sizeError);
				plan.bytes = sizeError ? 0 : size;
			}
			total += plan.bytes;
			plans.push_back(plan);
		}
		// Freeze files and track pictures go along whole, once per path and kind.
		std::vector<MediaCopy> trackFiles;
		addFreezeCopies(project, folder, false, trackFiles);
		addFreezeCopies(project, folder, true, trackFiles);
		addPictureCopies(project, folder, false, trackFiles);
		addPictureCopies(project, folder, true, trackFiles);
		std::vector<std::uintmax_t> trackSizes;
		for (const MediaCopy& file : trackFiles)
		{
			const std::uintmax_t size = fs::file_size(pathOf(file.from), error);
			trackSizes.push_back(error ? 0 : size);
			total += trackSizes.back();
		}

		// The files and folders in the project's Mixdown folder as they are now, without the backup's own folder.
		// Files and folders that can't be read are reported as missing, as media are, and the backup goes on.
		Json missing = Json::array();
		std::vector<Mixdown> mixdowns;
		const fs::path mixdownFolder = options.mixdownFolder.empty() ? fs::path() : pathOf(options.mixdownFolder);
		if (!mixdownFolder.empty() && fs::is_directory(mixdownFolder, error))
		{
			listMixdowns(mixdownFolder, mixdownFolder, folder, mixdowns, missing);
			// In the order of their names, so that of two names that differ only in case the same one keeps it.
			std::sort(mixdowns.begin(), mixdowns.end(),
				[](const Mixdown& a, const Mixdown& b) { return a.relative < b.relative; });
		}
		for (const Mixdown& mixdown : mixdowns)
			total += mixdown.bytes;

		std::uintmax_t done = 0;
		std::string detail;
		const auto advance = [&](size_t bytes)
		{
			done += bytes;
			job.checkCancelled();
			job.progress(static_cast<double>(done) / static_cast<double>(total), detail);
		};

		std::set<std::string> taken;
		int files = 0;
		for (const Plan& plan : plans)
		{
			job.checkCancelled();
			MediaFile& media = project.media.at(plan.media);
			const fs::path source = pathOf(media.path);
			detail = source.filename().u8string();
			job.progress(static_cast<double>(done) / static_cast<double>(total), detail);

			std::unique_ptr<AudioFileReader> reader;
			std::vector<Range> ranges;
			if (plan.minimize)
			{
				try
				{
					reader = AudioFileReader::open(media.path);
				}
				catch (const AudioFileError&)
				{
					missing.push_back({{"media", media.id}, {"path", media.path}});
					done += plan.bytes;
					continue;
				}
				const AudioFileInfo& info = reader->info();
				const auto handle = static_cast<time::Samples>(std::llround(options.handles * info.sampleRate));
				ranges = usedRanges(
					project, media.id, info.frames, handle, resamplingStep(info.sampleRate, project.sampleRate));
				// Nothing to leave out, events that can't be mapped, or a file that minimizing would change: the file
				// goes along as it is.
				if (ranges.empty() || (ranges.size() == 1 && ranges[0].start == 0 && ranges[0].end == info.frames) ||
					!canMinimize(info))
					reader.reset();
			}
			else
			{
				// Opened as the readers open files, so the check doesn't lock a file the project plays (#963).
				if (const detail::File readable = detail::openFile(source.u8string(), "rb");
					!readable || fs::is_directory(source, error))
				{
					missing.push_back({{"media", media.id}, {"path", media.path}});
					done += plan.bytes;
					continue;
				}
			}

			fs::create_directories(audio, error);
			if (error)
				throw std::runtime_error("can't create " + audio.u8string() + ": " + error.message());
			if (reader)
			{
				const WriteOptions format = minimizedFormat(reader->info());
				const fs::path target = createFreeFile(audio, minimizedName(source, reader->info(), format), taken);
				cleanup.add(target);
				writeRanges(*reader, ranges, target, format, advance);
				forEveryAudioEvent(project,
					[&](AudioEvent& event)
					{
						if (project.clips.at(event.clip).media != media.id)
							return;
						const time::Samples offset = event.offset;
						const auto range = std::find_if(ranges.cbegin(), ranges.cend(),
							[offset](const Range& r) { return offset >= r.start && offset < r.end; });
						if (range != ranges.cend())
							event.offset = event.offset - range->start + range->target;
					});
				media.length = ranges.back().target + (ranges.back().end - ranges.back().start);
				media.path = target.u8string();
			}
			else
			{
				const fs::path target = createFreeFile(audio, source.filename(), taken);
				cleanup.add(target);
				copyFile(source, target, advance);
				media.path = target.u8string();
			}
			++files;
		}

		std::map<fs::path, std::set<std::string>> takenTrackFiles;
		// A missing source may point into the empty destination. Don't give its name to another track's copy.
		for (const MediaCopy& file : trackFiles)
			if (isInside(file.from, folder))
				takenTrackFiles[folder / (file.picture ? "Track Pictures" : "Freeze")].insert(
					foldedName(pathOf(file.from).filename()));
		for (size_t i = 0; i < trackFiles.size(); ++i)
		{
			const MediaCopy& file = trackFiles[i];
			job.checkCancelled();
			const fs::path source = pathOf(file.from);
			detail = source.filename().u8string();
			job.progress(static_cast<double>(done) / static_cast<double>(total), detail);
			if (const detail::File readable = detail::openFile(source.u8string(), "rb");
				!readable || !fs::is_regular_file(source, error))
			{
				for (const ObjectId id : file.tracks)
				{
					Json entry = {{"track", id}, {"path", file.from}};
					if (file.picture)
						entry["picture"] = true;
					missing.push_back(std::move(entry));
				}
				done += trackSizes[i];
				continue;
			}
			const fs::path targetFolder = folder / (file.picture ? "Track Pictures" : "Freeze");
			fs::create_directories(targetFolder, error);
			if (error)
				throw std::runtime_error("can't create " + targetFolder.u8string() + ": " + error.message());
			const fs::path target = createFreeFile(targetFolder, source.filename(), takenTrackFiles[targetFolder]);
			cleanup.add(target);
			copyFile(source, target, advance);
			for (const ObjectId id : file.tracks)
			{
				Track& track = project.trackById.at(id);
				if (file.picture)
					track.picture = target.u8string();
				else if (track.frozen)
					track.frozen->path = target.u8string();
			}
			++files;
		}

		// Files and folders under free names, as media: names that differ only in case, from a file system that tells
		// them apart, don't overwrite each other or clash, as a file A and a folder a, on one that doesn't. A folder
		// comes before what it holds (sorted).
		std::map<fs::path, fs::path> folderCopies;               // folder in the Mixdown folder -> its copy
		std::map<fs::path, std::set<std::string>> takenMixdowns; // copied folder -> folded names in it
		if (!mixdowns.empty())
			cleanup.createFolders(folder / "Mixdown");
		for (const Mixdown& mixdown : mixdowns)
		{
			job.checkCancelled();
			const auto parentCopy = folderCopies.find(mixdown.relative.parent_path());
			const fs::path parent = parentCopy != folderCopies.end() ? parentCopy->second : folder / "Mixdown";
			std::set<std::string>& takenNames = takenMixdowns[parent];
			if (mixdown.folder)
			{
				folderCopies[mixdown.relative] =
					cleanup.createFreeFolder(parent, mixdown.relative.filename(), takenNames);
				continue;
			}
			const fs::path source = mixdownFolder / mixdown.relative;
			if (const detail::File readable = detail::openFile(source.u8string(), "rb"); !readable)
			{
				missing.push_back({{"path", source.u8string()}});
				done += mixdown.bytes;
				continue;
			}
			detail = mixdown.relative.filename().u8string();
			job.progress(static_cast<double>(done) / static_cast<double>(total), detail);
			const fs::path copy = createFreeFile(parent, mixdown.relative.filename(), takenNames);
			cleanup.add(copy);
			copyFile(source, copy, advance);
		}

		job.checkCancelled();
		std::set<std::string> projectFiles;
		const fs::path file = createFreeFile(folder, fs::u8path(options.name + ".dawproject"), projectFiles);
		cleanup.add(file);
		DawProjectSaveOptions save;
		save.embedMedia = false;
		saveDawProject(project, file.u8string(), save);
		job.checkCancelled();
		cleanup.done();
		job.progress(1.0, {});
		return {{"file", file.u8string()}, {"files", files}, {"missing", std::move(missing)}};
	}
}
