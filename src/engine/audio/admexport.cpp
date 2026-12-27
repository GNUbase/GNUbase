// SPDX-License-Identifier: GPL-3.0-or-later
// adm.export (#189, docs/features/object-audio.md, reference manual pp. 837-838, 850, 1547): a bed and objects as an
// ADM Broadcast Wave file.
#include "engine/audio/admdocument.h"
#include "engine/audio/audioengine.h"
#include "engine/audio/automation.h"
#include "engine/audio/mixdown.h"
#include "engine/audio/mixdownfiles.h"
#include "engine/audiofile/audiofile.h"
#include "engine/engine.h"

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <iterator>
#include <memory>
#include <random>
#include <set>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

namespace fs = std::filesystem;

namespace gnubase::engine
{
	namespace
	{
		void require(bool condition, const std::string& message)
		{
			if (!condition)
				throw CommandError(message);
		}

		constexpr size_t g_maxObjects = 128; // reference manual p. 837
		constexpr int g_blocksPerSecond = 100;

		// The bed formats of the reference's renderer (p. 839).
		bool isBedFormat(ChannelFormat format)
		{
			switch (format)
			{
			case ChannelFormat::Stereo:
			case ChannelFormat::Lrc:
			case ChannelFormat::Surround50:
			case ChannelFormat::Surround51:
			case ChannelFormat::Surround70:
			case ChannelFormat::Surround71:
			case ChannelFormat::Surround702:
			case ChannelFormat::Surround712:
				return true;
			default:
				return false;
			}
		}

		// A parameter of a channel's panner where it is at a position: its lane's value, or the static one.
		double valueAt(
			const RenderChannel& channel, const AutomationTarget& target, double fixed, time::Samples position)
		{
			for (const RenderAutomationLane& lane : channel.automation)
				if (lane.target == target && !lane.points.empty())
					return automationValue(lane.points, position);
			return fixed;
		}

		// Only what places a channel's sources: its panner and, unless that is bypassed, the panner's automation.
		RenderChannel pannerOf(const RenderChannel& channel)
		{
			RenderChannel panner;
			panner.format = channel.format;
			panner.pan = channel.pan;
			panner.panBypass = channel.panBypass;
			panner.sections.surround = channel.sections.surround;
			if (!channel.panBypass)
				std::copy_if(channel.automation.begin(), channel.automation.end(),
					std::back_inserter(panner.automation),
					[](const RenderAutomationLane& lane)
					{
						return !lane.points.empty() &&
							(lane.target.type == AutomationTargetType::Pan ||
								(lane.target.type == AutomationTargetType::Strip &&
									isSurroundPan(lane.target.parameter)));
					});
			return panner;
		}

		// Where one of a channel's sources (pannerOf) is over [start, end), in blocks of a hundredth of a second.
		std::vector<adm::Block> blocksOf(const RenderChannel& channel, int source, time::Samples start,
			time::Samples end, double sampleRate, const JobContext& job)
		{
			const auto positionAt = [&](time::Samples position)
			{
				if (channel.panBypass)
					return sourcePosition(channelCount(channel.format), source, 0.0, {});
				SurroundPan pan;
				for (uint32_t i = 0; i < g_surroundFields.size(); ++i)
				{
					const uint32_t id = StripParameter::SurroundFront + i;
					pan.*g_surroundFields[i].member = valueAt(channel, {AutomationTargetType::Strip, id, 0, 0, 0},
						stripValue(channel.sections, id), position);
				}
				const double x = valueAt(channel, {AutomationTargetType::Pan, 0, 0, 0, 0}, channel.pan, position);
				RoomPosition at = sourcePosition(channelCount(channel.format), source, x, pan);
				for (double* coordinate : {&at.x, &at.y, &at.z})
					*coordinate = std::clamp(*coordinate, -1.0, 1.0);
				return at;
			};
			if (channel.automation.empty())
				return {adm::Block{0, end - start, positionAt(start)}};
			std::vector<adm::Block> blocks;
			for (int64_t i = 0;; ++i)
			{
				job.checkCancelled();
				const auto frame = [&](int64_t block)
				{
					return static_cast<time::Samples>(
						std::llround(static_cast<double>(block) * sampleRate / g_blocksPerSecond));
				};
				const time::Samples from = frame(i);
				if (from >= end - start)
					break;
				const time::Samples until = std::min(frame(i + 1), end - start);
				// A block ends at its position. The first one has none before it to come from and stands at its start.
				blocks.push_back({from, until - from, positionAt(start + (i == 0 ? 0 : until))});
			}
			adm::simplify(blocks);
			return blocks;
		}

		// A folder for a render's files, gone with it.
		class RenderFolder
		{
		public:
			RenderFolder()
				: m_path(fs::temp_directory_path() / "gnubase" / ("adm-" + std::to_string(std::random_device{}())))
			{
			}
			~RenderFolder()
			{
				std::error_code ignored;
				fs::remove_all(m_path, ignored);
			}
			RenderFolder(const RenderFolder&) = delete;
			RenderFolder& operator=(const RenderFolder&) = delete;
			RenderFolder(RenderFolder&&) = delete;
			RenderFolder& operator=(RenderFolder&&) = delete;

			std::string path() const { return m_path.u8string(); }

		private:
			fs::path m_path;
		};

		// Writes the renders, whose files all have scene's frames, side by side into the file at path, replacing it.
		void writeFile(
			const std::vector<std::string>& renders, const adm::Scene& scene, const fs::path& path, JobContext& job)
		{
			std::vector<std::unique_ptr<AudioFileReader>> readers;
			WriteOptions options;
			options.sampleRate = scene.sampleRate;
			options.channels = 0;
			options.axml = adm::axml(scene);
			options.chna = adm::chna(scene);
			for (const std::string& render : renders)
			{
				readers.push_back(AudioFileReader::open(render));
				options.channels += readers.back()->info().channels;
			}
			fs::path part = path;
			part += ".part";
			try
			{
				const std::unique_ptr<AudioFileWriter> writer = AudioFileWriter::create(part.u8string(), options);
				constexpr size_t blockFrames = 4096;
				const auto channels = static_cast<size_t>(options.channels);
				std::vector<float> block(blockFrames * channels);
				std::vector<float> source;
				for (time::Samples done = 0; done < scene.frames; done += static_cast<time::Samples>(blockFrames))
				{
					job.checkCancelled();
					job.progress(static_cast<double>(done) / static_cast<double>(scene.frames), "Writing the file");
					const auto count = static_cast<size_t>(std::min<time::Samples>(scene.frames - done, blockFrames));
					std::fill(block.begin(), block.end(), 0.0f);
					size_t first = 0;
					for (const std::unique_ptr<AudioFileReader>& reader : readers)
					{
						const auto width = static_cast<size_t>(reader->info().channels);
						source.resize(count * width);
						const size_t read = reader->read(source.data(), count);
						for (size_t frame = 0; frame < read; ++frame)
							std::copy_n(
								source.data() + (frame * width), width, block.data() + (frame * channels) + first);
						first += width;
					}
					writer->write(block.data(), count);
				}
				writer->close();
				fs::rename(part, path);
			}
			catch (...)
			{
				std::error_code ignored;
				fs::remove(part, ignored);
				throw;
			}
		}
	}

	Jobs::Work AudioEngine::admWork(const Json& parameters, const Json& project)
	{
		const RenderSnapshot& snapshot = m_snapshots.latest();
		const auto start = parameters.value("start", m_transport.settings().left);
		const auto end = parameters.value("end", m_transport.settings().right);
		require(end > start, "the range is empty: end must be after start");
		const Json objects = parameters.value("objects", Json::array());
		require(parameters.contains("bed") || !objects.empty(), "give a bed, objects or both");

		adm::Scene scene;
		scene.programme = project.at("name").get<std::string>();
		scene.sampleRate = snapshot.sampleRate;
		scene.frames = end - start;
		std::set<ObjectId> inBed;
		if (parameters.contains("bed"))
		{
			const auto id = parameters.at("bed").get<ObjectId>();
			for (const RenderBus& bus : snapshot.busses)
				if (bus.id == id && bus.direction == BusDirection::Output)
					scene.bed.format = bus.format;
			for (const RenderChannel& channel : snapshot.channels)
				if (channel.id == id)
					scene.bed.format =
						channel.panner == Panner::Decoder ? channel.format : channelOutputFormat(channel);
			require(scene.bed.format != ChannelFormat::None,
				"there is no output bus or audio channel " + std::to_string(id));
			require(isBedFormat(scene.bed.format),
				"a bed is stereo, LRC, 5.0, 5.1, 7.0, 7.1, 7.0.2 or 7.1.2, not " +
					std::string(formatName(scene.bed.format)));
			scene.bed.name = objectName(project, id);
			inBed = upstreamObjects(snapshot, {id});
		}
		std::vector<ObjectId> sources;
		std::vector<RenderChannel> panners; // of sources
		for (const Json& object : objects)
		{
			const auto id = object.at("channel").get<ObjectId>();
			const auto channel = std::find_if(snapshot.channels.begin(), snapshot.channels.end(),
				[id](const RenderChannel& each) { return each.id == id && each.format != ChannelFormat::None; });
			require(channel != snapshot.channels.end(), "there is no audio channel " + std::to_string(id));
			const std::string name = object.value("name", objectName(project, id));
			require(channel->format == ChannelFormat::Mono || channel->format == ChannelFormat::Stereo,
				name + " is " + formatName(channel->format) + ": an object's channel is mono or stereo");
			require(std::find(sources.begin(), sources.end(), id) == sources.end(), name + " is in objects twice");
			require(inBed.count(id) == 0,
				name + " plays into the bed, so the file would have it twice: route it past the bed's channel");
			// The objects are rendered after the fader, before these slots.
			for (const RenderSlot& slot : channel->slots)
				require(slot.preFader || slot.bypass || !slot.active,
					slotName(project, slot.id) +
						" is in a post-fader slot, which an object is exported without: bypass it or move it before "
						"the fader");
			sources.push_back(id);
			panners.push_back(pannerOf(*channel));
			const int count = channelCount(channel->format);
			for (int source = 0; source < count; ++source)
				scene.objects.push_back({count == 1 ? name : name + (source == 0 ? " L" : " R"), {}});
		}
		require(scene.objects.size() <= g_maxObjects, "a file has at most 128 objects");

		// The bed as it plays, and the objects after their faders but before their panners, whose settings are
		// metadata.
		const auto folder = std::make_shared<RenderFolder>();
		std::shared_ptr<const Project> document;
		const auto render = [&](const char* name, const std::vector<ObjectId>& channels, const char* point)
		{
			return exportWork({{"folder", folder->path()}, {"name", name}, {"channels", channels}, {"point", point},
								  {"start", start}, {"end", end}, {"sampleFormat", "float32"}},
				project, document);
		};
		std::vector<Jobs::Work> renders;
		if (parameters.contains("bed"))
			renders.push_back(render("bed", {parameters.at("bed").get<ObjectId>()}, "output"));
		if (!sources.empty())
			renders.push_back(render("objects", sources, "fader"));
		const fs::path path = fs::absolute(fs::u8path(parameters.at("path").get<std::string>()));
		return [renders = std::move(renders), folder, planned = std::move(scene), panners = std::move(panners), start,
				   end, path](JobContext& job)
		{
			std::error_code error;
			fs::create_directories(path.parent_path(), error);
			require(!error, "can't create the folder " + path.parent_path().u8string() + ": " + error.message());
			std::vector<std::string> files;
			for (size_t i = 0; i < renders.size(); ++i)
			{
				SerialProgress progress(job, i, renders.size() + 1, "");
				const Json rendered = renders[i](progress);
				for (const Json& file : rendered.at("files"))
					files.push_back(file.at("path").get<std::string>());
			}
			SerialProgress progress(job, renders.size(), renders.size() + 1, "");
			// Here, as automation in steps of 10 ms takes a while for many objects.
			adm::Scene scene = planned;
			auto object = scene.objects.begin();
			for (const RenderChannel& panner : panners)
				for (int source = 0; source < channelCount(panner.format); ++source, ++object)
					object->blocks = blocksOf(panner, source, start, end, scene.sampleRate, progress);
			try
			{
				writeFile(files, scene, path, progress);
			}
			catch (const AudioFileError& error)
			{
				throw CommandError(std::string("can't write the ADM file: ") + error.what());
			}
			catch (const fs::filesystem_error& error)
			{
				throw CommandError(std::string("can't write the ADM file: ") + error.what());
			}
			return Json{{"path", path.u8string()}, {"frames", scene.frames},
				{"channels", static_cast<size_t>(channelCount(scene.bed.format)) + scene.objects.size()},
				{"objects", scene.objects.size()}};
		};
	}

	void AudioEngine::registerAdmCommands(Engine& engine)
	{
		engine.registerCommand(
			{"adm.export", 1,
				"Exports object-based audio as an ADM Broadcast Wave file (reference manual pp. 837-838, 850, 1547): a "
				"WAV "
				"file at path, whose folder is created if needed, with 24-bit samples at the project's sample rate and "
				"the Audio Definition Model (ITU-R "
				"BS.2076) in its axml and chna chunks. An existing file is replaced. bed is an output bus or a "
				"channel, "
				"usually a group channel, in stereo, LRC, 5.0, 5.1, 7.0, 7.1, 7.0.2 or 7.1.2: its audio as it plays, "
				"one "
				"file channel per speaker. objects are up to 128 mono objects: each entry's channel (an audio, "
				"instrument, group or effect channel; a stereo one makes two objects) is written after its fader and "
				"before its panner, with name, its track's by default. Where the channel's surround panner puts it "
				"(pan "
				"and channel.set's surround front, height, width and rotation, with their automation in steps of 10 "
				"ms) "
				"is the object's position; the other panner settings aren't exported. An object's channel must not "
				"play into the bed, nor have a plugin in a post-fader slot that is active and not bypassed, which the "
				"file would lack. start and end are the range in project samples (default: the left to the right "
				"locator). "
				"Refused where mixdown.export is. Returns a cancellable job immediately, whose result has the file's "
				"absolute path, frames, channels and number of objects.",
				Json::parse(R"({"type": "object", "additionalProperties": false, "required": ["path"], "properties": {
					"path": {"type": "string", "minLength": 1}, "bed": {"type": "integer"},
					"objects": {"type": "array", "items": {"type": "object", "additionalProperties": false,
						"required": ["channel"], "properties": {"channel": {"type": "integer"},
							"name": {"type": "string", "minLength": 1}}}},
					"start": {"type": "integer", "minimum": 0}, "end": {"type": "integer", "minimum": 0}}})"),
				{{"type", "object"}, {"properties", {{"job", Jobs::schema()}}}, {"required", {"job"}}}, false},
			[this, &engine](CommandContext& context)
			{ return engine.startJob("adm.export", admWork(context.parameters(), context.call("project.get"))); });
	}
}
