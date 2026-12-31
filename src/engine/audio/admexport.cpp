// SPDX-License-Identifier: GPL-3.0-or-later
// adm.export (#189, docs/features/object-audio.md, reference manual pp. 837-838, 850, 1547): a bed and objects as an
// ADM Broadcast Wave file.
#include "engine/audio/admdocument.h"
#include "engine/audio/audioengine.h"
#include "engine/audio/automation.h"
#include "engine/audio/mixdown.h"
#include "engine/audio/mixdownfiles.h"
#include "engine/audiofile/audiofile.h"
#include "engine/document/serialize.h"
#include "engine/engine.h"
#include "platform/files.h"

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <iterator>
#include <map>
#include <memory>
#include <optional>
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
				for (const SurroundField& field : g_surroundFields)
				{
					const auto id = static_cast<uint32_t>(field.id);
					pan.*field.member = valueAt(channel, {AutomationTargetType::Strip, id, 0, 0, 0},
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
				files::replaceDurably(part, path);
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
		const bool structure = parameters.value("structure", false);

		struct Request
		{
			ObjectId channel = 0;
			std::string name; // empty for the name of the channel's object in the project
			int objectId = 0; // the renderer input of the first channel; 0 where adm.export numbers them
		};
		// The Object Mode settings saved on a channel, also where the channel isn't an object's source track.
		const auto savedObjectMode = [&project](ObjectId channelId)
		{
			SurroundPan settings;
			if (const auto channels = project.find("channels"); channels != project.end() && channels->is_array())
				for (const Json& channel : *channels)
					if (channel.at("id") == channelId && channel.contains("surround"))
					{
						settings = sectionsFromJson({{"surround", channel.at("surround")}}).surround;
						break;
					}
			return settings;
		};
		std::optional<Request> bedRequest;
		std::vector<Request> objectRequests;
		if (structure)
		{
			require(!parameters.contains("bed") && !parameters.contains("objects"),
				"structure exports the saved ADM object structure: give no bed or objects");
			const Json& items = project.at("adm").at("objects");
			require(!items.empty(), "the ADM object structure is empty");
			const auto channelOf = [&project](const Json& item)
			{
				const std::string name = item.at("name").get<std::string>();
				const auto track = item.at("track").get<ObjectId>();
				require(track != 0, name + " has no source track");
				for (const Json& candidate : project.at("tracks"))
					if (candidate.at("id") == track)
					{
						const auto channel = candidate.at("channel").get<ObjectId>();
						require(channel != 0, name + "'s source track has no channel");
						return channel;
					}
				throw CommandError(name + "'s source track " + std::to_string(track) + " is gone");
			};
			for (const Json& item : items)
			{
				Request request{channelOf(item), item.at("name").get<std::string>(), item.at("objectId").get<int>()};
				if (item.value("bed", false))
					bedRequest = std::move(request);
				else
					objectRequests.push_back(std::move(request));
			}
			std::stable_sort(objectRequests.begin(), objectRequests.end(),
				[](const Request& a, const Request& b) { return a.objectId < b.objectId; });
		}
		else
		{
			const Json objects = parameters.value("objects", Json::array());
			require(parameters.contains("bed") || !objects.empty(), "give a bed, objects or both");
			if (parameters.contains("bed"))
				bedRequest = Request{parameters.at("bed").get<ObjectId>(), std::string(), 0};
			for (const Json& object : objects)
				objectRequests.push_back(
					Request{object.at("channel").get<ObjectId>(), object.value("name", std::string()), 0});
		}

		adm::Scene scene;
		scene.programme = project.at("name").get<std::string>();
		scene.sampleRate = snapshot.sampleRate;
		scene.frames = end - start;
		// The renderer's trim and downmix settings saved with the project, as adm.get has them; the defaults
		// otherwise.
		if (const auto adm = project.find("adm"); adm != project.end() && adm->is_object())
			if (const auto trim = adm->find("trimDownmix"); trim != adm->end() && trim->is_object())
			{
				adm::RendererTrimDownmix& settings = scene.trimDownmix;
				settings.automatic = trim->value("automatic", settings.automatic);
				settings.stereoMode = trim->value("stereoMode", settings.stereoMode);
				settings.surround51Mode = trim->value("surround51Mode", settings.surround51Mode);
				const auto read = [trim](const char* name, adm::TrimBalance& balance)
				{
					const auto downmixes = trim->find("downmixes");
					if (downmixes == trim->end() || !downmixes->is_object())
						return;
					const auto entry = downmixes->find(name);
					if (entry == downmixes->end() || !entry->is_object())
						return;
					balance.surroundTrim = entry->value("surroundTrim", balance.surroundTrim);
					balance.heightTrim = entry->value("heightTrim", balance.heightTrim);
					balance.overheadBalance = entry->value("overheadBalance", balance.overheadBalance);
					balance.listenerBalance = entry->value("listenerBalance", balance.listenerBalance);
				};
				read("stereoDirect", settings.stereoDirect);
				read("surround51Stereo", settings.surround51Stereo);
				read("surround512", settings.surround512);
				read("surround514", settings.surround514);
				read("surround71", settings.surround71);
			}
		std::set<ObjectId> inBed;
		std::map<int, std::string> inputs; // the renderer input and the item that uses it
		const auto useInputs = [&inputs, structure](const std::string& name, int objectId, int count)
		{
			require(objectId >= 1 && objectId + count - 1 <= 128,
				structure ? name + " needs " + std::to_string(count) + " renderer inputs from object ID " +
						std::to_string(objectId) + ", beyond 128"
						  : "the bed and objects need more than the renderer's 128 inputs");
			for (int input = objectId; input < objectId + count; ++input)
			{
				const auto used = inputs.find(input);
				if (used != inputs.end())
					throw CommandError(
						"object ID " + std::to_string(input) + " is used by " + used->second + " and " + name);
				inputs[input] = name;
			}
		};
		int nextInput = 1;
		if (bedRequest.has_value())
		{
			const auto id = bedRequest->channel;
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
			scene.bed.name = bedRequest->name.empty() ? objectName(project, id) : bedRequest->name;
			const int count = channelCount(scene.bed.format);
			scene.bed.objectId = structure ? bedRequest->objectId : nextInput;
			useInputs(scene.bed.name, scene.bed.objectId, count);
			nextInput = scene.bed.objectId + count;
			inBed = upstreamObjects(snapshot, {id});
		}
		std::vector<ObjectId> sources;
		std::vector<RenderChannel> panners; // of sources
		for (const Request& request : objectRequests)
		{
			const auto id = request.channel;
			const auto channel = std::find_if(snapshot.channels.begin(), snapshot.channels.end(),
				[id](const RenderChannel& each) { return each.id == id && each.format != ChannelFormat::None; });
			require(channel != snapshot.channels.end(), "there is no audio channel " + std::to_string(id));
			const std::string name = request.name.empty() ? objectName(project, id) : request.name;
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
			const int count = channelCount(channel->format);
			const int objectId = structure ? request.objectId : nextInput;
			useInputs(name, objectId, count);
			nextInput = objectId + count;
			sources.push_back(id);
			panners.push_back(pannerOf(*channel));
			const SurroundPan objectMode = savedObjectMode(id);
			for (int source = 0; source < count; ++source)
			{
				adm::Object object;
				object.name = count == 1 ? name : name + (source == 0 ? " L" : " R");
				object.objectId = objectId + source;
				object.objectZones = objectMode.objectZones;
				object.speakerSnap = objectMode.speakerSnap;
				object.objectSize = objectMode.objectSize;
				scene.objects.push_back(std::move(object));
			}
		}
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
		if (bedRequest.has_value())
			renders.push_back(render("bed", {bedRequest->channel}, "output"));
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
				"before its panner, with name, its track's by default. The bed and objects share the renderer's 128 "
				"inputs: the bed takes one per speaker and each object one per channel, so a ten-channel bed leaves "
				"118 "
				"objects (reference manual p. 838), and more is refused. Where the channel's surround panner puts it "
				"(pan "
				"and channel.set's surround front, height, width and rotation, with their automation in steps of 10 "
				"ms) "
				"is the object's position; the other panner settings aren't exported, except the Object Mode's "
				"objectZones, speakerSnap and objectSize (reference manual p. 854): inactive zones exclude their "
				"areas, Speaker Snap is a channel lock and Object Size sets width, height and depth. The project's "
				"renderer trim and downmix settings (pp. 845-846, 850) are written in a rendererTrimDownmix element "
				"of the axml chunk, with automatic, stereoMode and surround51Mode attributes and a downmix child for "
				"each of the stereoDirect, surround51Stereo, surround512, surround514 and surround71 downmixes with "
				"surroundTrim, heightTrim, overheadBalance and listenerBalance attributes. An object's "
				"channel must not "
				"play into the bed, nor have a plugin in a post-fader slot that is active and not bypassed, which the "
				"file would lack. start and end are the range in project samples (default: the left to the right "
				"locator). "
				"With structure true, no bed or objects are given: the bed and the objects of the ADM object "
				"structure saved with the project are exported, from their source tracks and names. Each item's "
				"objectId is the renderer input of its first channel: the bed takes one input per speaker of its "
				"format and a stereo source two, the inputs after its object ID. Together the bed and objects may pass "
				"at most 128 renderer inputs, as without structure. The bed's channels come first in the file, then "
				"the objects by object ID, "
				"and each audio object's ID is 0x1000 plus its renderer input. An item without a source track, or "
				"whose "
				"renderer inputs pass 128 or overlap another item's, is refused. "
				"Refused where mixdown.export is. Returns a cancellable job immediately, whose result has the file's "
				"absolute path, frames, channels and number of objects.",
				Json::parse(R"({"type": "object", "additionalProperties": false, "required": ["path"], "properties": {
					"path": {"type": "string", "minLength": 1}, "bed": {"type": "integer"},
					"objects": {"type": "array", "items": {"type": "object", "additionalProperties": false,
						"required": ["channel"], "properties": {"channel": {"type": "integer"},
							"name": {"type": "string", "minLength": 1}}}},
					"structure": {"type": "boolean"},
					"start": {"type": "integer", "minimum": 0}, "end": {"type": "integer", "minimum": 0}}})"),
				{{"type", "object"}, {"properties", {{"job", Jobs::schema()}}}, {"required", {"job"}}}, false},
			[this, &engine](CommandContext& context)
			{ return engine.startJob("adm.export", admWork(context.parameters(), context.call("project.get"))); });
	}
}
