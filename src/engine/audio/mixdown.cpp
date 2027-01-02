// SPDX-License-Identifier: GPL-3.0-or-later
// Exporting audio mixdowns (#115, docs/features/mixdown.md). mixdown.export renders a range offline, block by block
// as audio.render does, and writes what busses and channels put out to audio files; mixdown.quickExport writes the
// main mix of every event, with the tail of the effects. Each file is written twice: first as it is rendered, at
// 32-bit float into a part file next to it, then from there into its format, normalized and dithered.
#include "engine/audio/mixdown.h"
#include "engine/audio/audioengine.h"
#include "engine/audio/mixdownchunks.h"
#include "engine/audio/mixdownfiles.h"
#include "engine/audiofile/audiofile.h"
#include "engine/audiofile/file.h"
#include "engine/audiofile/resampler.h"
#include "engine/document/channelformat.h"
#include "engine/document/mixdownresult.h"
#include "engine/document/renderinplace.h"
#include "engine/document/rendersnapshot.h"
#include "engine/document/stripparameters.h"
#include "engine/dsp/dither.h"
#include "engine/engine.h"
#include "engine/jobs/jobs.h"
#include "engine/media/backup.h"
#include "engine/plugins/hostmanager.h"
#include "engine/plugins/slotinstances.h"
#include "engine/rulepresets.h"
#include "engine/settings/usersettings.h"
#include "platform/files.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <random>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

namespace gnubase::engine
{
	namespace
	{
		namespace fs = std::filesystem;

		constexpr double g_maxTailSeconds = 30.0;
		// Quick export's tail ends after the last sample that a 24-bit file doesn't hold as 0.
		constexpr float g_audible = 0.5f / 8388608.0f;
		constexpr size_t g_chunk = 4096; // frames per read and write of the second pass

		void require(bool condition, const std::string& message)
		{
			if (!condition)
				throw CommandError(message);
		}

		// A file naming scheme (reference manual pp. 1486-1488): attributes joined by the separator.
		struct NamingScheme
		{
			enum class Attribute : uint8_t
			{
				Name,
				FreeText,
				ChannelNumber,
				ChannelType,
				ChannelName,
				ProjectName,
				Counter,
				CycleMarkerName,
				CycleMarkerId
			};
			std::vector<std::pair<Attribute, std::string>> attributes; // the free text of FreeText
			std::string separator = " - ";
			int counterStart = 1;
			int digits = 1;
		};

		constexpr std::array<std::pair<const char*, NamingScheme::Attribute>, 9> g_namingAttributes = {
			{{"name", NamingScheme::Attribute::Name}, {"freeText", NamingScheme::Attribute::FreeText},
				{"channelNumber", NamingScheme::Attribute::ChannelNumber},
				{"channelType", NamingScheme::Attribute::ChannelType},
				{"channelName", NamingScheme::Attribute::ChannelName},
				{"projectName", NamingScheme::Attribute::ProjectName}, {"counter", NamingScheme::Attribute::Counter},
				{"cycleMarkerName", NamingScheme::Attribute::CycleMarkerName},
				{"cycleMarkerId", NamingScheme::Attribute::CycleMarkerId}}};

		// A range that an export writes files of: start to end, a cycle marker or an arranger chain (reference manual
		// pp. 1480-1481).
		struct ExportRange
		{
			enum class Kind : uint8_t
			{
				Positions,
				CycleMarker,
				ArrangerChain
			};
			Kind kind = Kind::Positions;
			ObjectId id = 0;
			std::string name;
			int number = 0; // the cycle marker's
			time::Samples start = 0;
			time::Samples end = 0;
			std::vector<FileSegment> segments; // a chain's steps, repeats included
		};

		struct FileFormat
		{
			AudioFormat format = AudioFormat::Wav;
			SampleFormat sampleFormat = SampleFormat::Int24;
			double sampleRate = 48000.0;
			bool dither = false;
			std::optional<double> normalize; // the peak in dBFS
			bool overwrite = false;
			std::optional<BroadcastInfo> broadcast;
			std::string channelMode = "interleaved";
			bool waveExtensible = true;
			bool rf64 = true;
			int flacCompression = 5;
			int mp3BitRate = 128; // the reference manual's "good" one for stereo (p. 1499)
			bool mp3HighQuality = false;
			int oggQuality = 3; // the default of Xiph's own encoder
			std::optional<FileTags> tags;
			bool realTime = false;
			std::optional<NamingScheme> naming;
			std::vector<FileMarker> markers;
			std::optional<IxmlInfo> ixml; // finish completes it for each file
		};

		constexpr std::array<std::pair<const char*, AudioFormat>, 5> g_formats = {
			{{"wav", AudioFormat::Wav}, {"aiff", AudioFormat::Aiff}, {"flac", AudioFormat::Flac},
				{"mp3", AudioFormat::Mp3}, {"ogg", AudioFormat::OggVorbis}}};

		WriteOptions writeOptions(const FileFormat& format, int channels)
		{
			WriteOptions options;
			options.format = format.format;
			options.sampleFormat = format.sampleFormat;
			options.sampleRate = format.sampleRate;
			options.channels = channels;
			options.broadcast = format.broadcast;
			options.waveExtensible = format.waveExtensible;
			options.rf64 = format.rf64 ? Rf64::Auto : Rf64::Never;
			options.flacCompression = format.flacCompression;
			options.markers = format.markers;
			options.mp3BitRate = format.mp3BitRate;
			options.mp3HighQuality = format.mp3HighQuality;
			options.oggQuality = format.oggQuality;
			options.tags = format.tags;
			return options;
		}

		// The sample rate of an MP3 file in high-quality mode, which doesn't take the user's (reference manual p.
		// 1499): the project's, or if MP3 doesn't have it, 44.1 kHz for its multiples and 48 kHz for the others.
		double mp3Rate(double projectRate)
		{
			for (const double rate : {8000.0, 11025.0, 12000.0, 16000.0, 22050.0, 24000.0, 32000.0, 44100.0, 48000.0})
				if (projectRate == rate)
					return rate;
			return std::fmod(projectRate, 11025.0) == 0.0 ? 44100.0 : 48000.0;
		}

		// The order in which Ogg Vorbis stores the speakers (Vorbis I specification, section 4.3.9): each file
		// channel's index in layout. Layouts that Vorbis doesn't have keep the same order; players take them for the
		// one it has with as many channels.
		std::vector<int> vorbisOrder(const std::vector<Speaker>& layout)
		{
			constexpr std::array<Speaker, 10> order{Speaker::M, Speaker::L, Speaker::C, Speaker::R, Speaker::Sl,
				Speaker::Sr, Speaker::Ls, Speaker::Rs, Speaker::Cs, Speaker::Lfe};
			std::vector<int> result;
			for (const Speaker speaker : order)
				if (const auto found = std::find(layout.begin(), layout.end(), speaker); found != layout.end())
					result.push_back(static_cast<int>(found - layout.begin()));
			// Vorbis knows no top speakers or Ambisonics.
			for (size_t c = 0; c < layout.size(); ++c)
				if (std::find(order.begin(), order.end(), layout[c]) == order.end())
					result.push_back(static_cast<int>(c));
			return result;
		}

		void useLiveStates(RenderSnapshot& snapshot, plugins::SlotInstances::LiveStates states)
		{
			const auto useIn = [&states](std::optional<RenderSlot>* instrument, std::vector<RenderSlot>& slots,
								   const std::vector<RenderAutomationLane>& automation,
								   const std::vector<RenderModulator>& modulators)
			{
				const auto use = [&](RenderSlot& slot, AutomationTargetType type)
				{
					const auto live = states.find(slot.id);
					if (live == states.end())
						return;
					// The gaps of the lanes play the values set (channelAutomation), and modulators move around them.
					const auto keep = [&](const AutomationTarget& target)
					{
						if (target.type == type && (type == AutomationTargetType::Instrument || target.slot == slot.id))
							if (const auto set = slot.parameters.find(target.parameter); set != slot.parameters.end())
								live->second.automated.insert(*set);
					};
					for (const RenderAutomationLane& lane : automation)
						keep(lane.target);
					for (const RenderModulator& render : modulators)
						for (const ModulatorConnection& connection : render.modulator.connections)
							keep(connection.target);
					live->second.store(slot.plugin, slot.state, slot.parameters);
				};
				if (instrument != nullptr && instrument->has_value())
					use(**instrument, AutomationTargetType::Instrument);
				for (RenderSlot& slot : slots)
					use(slot, AutomationTargetType::Plugin);
			};
			for (RenderChannel& channel : snapshot.channels)
				useIn(&channel.instrumentSlot, channel.slots, channel.automation, channel.modulators);
			for (RenderBus& bus : snapshot.busses)
				useIn(nullptr, bus.slots, bus.automation, {});
		}

		// Keep what upstreamObjects finds. Formats and panners are already compiled, so removing a downstream
		// destination cannot change them.
		RenderSnapshot renderSnapshot(const RenderSnapshot& snapshot, const std::vector<ObjectId>& targets)
		{
			// Every field as it is, so that one added later isn't left at its default (#1850), but the three lists and
			// the arranger plan: a render plays the timeline range it is asked for, also in arranger mode (#2948).
			RenderSnapshot result = snapshot;
			result.arranger = std::make_shared<const ArrangerPlan>();
			// A render has no live input, so its layers need no source to play it (#1854).
			for (RenderChannel& channel : result.channels)
				channel.layerOf = -1;
			const std::set<ObjectId> objects = upstreamObjects(result, targets);
			std::vector<RenderChannel> all = std::move(result.channels);
			result.busses.clear();
			result.channels.clear();
			result.media.clear();
			std::vector<int> busses(snapshot.busses.size(), -1);
			std::vector<int> channels(all.size(), -1);
			std::vector<int> media(snapshot.media.size(), -1);
			for (size_t i = 0; i < snapshot.busses.size(); ++i)
				if (objects.count(snapshot.busses[i].id) != 0)
				{
					busses[i] = static_cast<int>(result.busses.size());
					result.busses.push_back(snapshot.busses[i]);
				}
			for (size_t i = 0; i < all.size(); ++i)
				if (objects.count(all[i].id) != 0)
				{
					channels[i] = static_cast<int>(result.channels.size());
					result.channels.push_back(std::move(all[i]));
				}
			const auto remapSideChain = [&channels](std::vector<RenderSideChainSource>& sources)
			{
				for (RenderSideChainSource& source : sources)
					if (source.channel >= 0)
						source.channel = channels.at(static_cast<size_t>(source.channel));
				sources.erase(std::remove_if(sources.begin(), sources.end(),
								  [](const RenderSideChainSource& source) { return source.channel < 0; }),
					sources.end());
			};
			for (auto& bus : result.busses)
			{
				if (bus.parent >= 0)
					bus.parent = busses.at(static_cast<size_t>(bus.parent));
				for (RenderSlot& slot : bus.slots)
					remapSideChain(slot.sideChain);
				remapSideChain(bus.stripSideChain);
			}
			for (auto& channel : result.channels)
			{
				channel.cueSends.clear(); // cue mixes are monitoring outputs, not part of a mixdown
				if (channel.input >= 0)
					channel.input = busses.at(static_cast<size_t>(channel.input));
				if (channel.inputMix.kind != RenderTarget::Kind::None)
				{
					const auto& indices = channel.inputMix.kind == RenderTarget::Kind::Bus ? busses : channels;
					channel.inputMix.index = indices.at(static_cast<size_t>(channel.inputMix.index));
					if (channel.inputMix.index < 0)
						channel.inputMix.kind = RenderTarget::Kind::None;
				}
				if (channel.output.kind != RenderTarget::Kind::None)
				{
					const auto& indices = channel.output.kind == RenderTarget::Kind::Bus ? busses : channels;
					channel.output.index = indices.at(static_cast<size_t>(channel.output.index));
					if (channel.output.index < 0)
						channel.output.kind = RenderTarget::Kind::None;
				}
				for (RenderTarget& target : channel.outputs)
				{
					if (target.kind == RenderTarget::Kind::None)
						continue;
					const auto& indices = target.kind == RenderTarget::Kind::Bus ? busses : channels;
					target.index = indices.at(static_cast<size_t>(target.index));
					if (target.index < 0)
						target.kind = RenderTarget::Kind::None;
				}
				channel.outputs.erase(
					std::remove_if(channel.outputs.begin(), channel.outputs.end(),
						[](const RenderTarget& target) { return target.kind == RenderTarget::Kind::None; }),
					channel.outputs.end());
				for (RenderDirectRoute& route : channel.directRoutes)
				{
					const auto& indices = route.target.kind == RenderTarget::Kind::Bus ? busses : channels;
					route.target.index = indices.at(static_cast<size_t>(route.target.index));
				}
				channel.directRoutes.erase(std::remove_if(channel.directRoutes.begin(), channel.directRoutes.end(),
											   [](const RenderDirectRoute& route) { return route.target.index < 0; }),
					channel.directRoutes.end());
				for (size_t i = 0; i < channel.midiSendOutputs.size(); ++i)
					if (int& output = channel.midiSendOutputs[i]; output >= 0)
					{
						output = channels.at(static_cast<size_t>(output));
						if (output < 0)
							channel.midiSends.slots[i].on = false; // never reroute an omitted send to the main output
					}
				for (auto& send : channel.sends)
				{
					if (send.destination >= 0)
						send.destination = channels.at(static_cast<size_t>(send.destination));
					if (send.bus >= 0)
					{
						send.bus = busses.at(static_cast<size_t>(send.bus));
						if (send.bus < 0)
							send.destination = -1;
					}
				}
				channel.sends.erase(std::remove_if(channel.sends.begin(), channel.sends.end(),
										[](const RenderSend& send) { return send.destination < 0 && send.bus < 0; }),
					channel.sends.end());
				for (auto& event : channel.audioEvents)
				{
					int& index = media.at(static_cast<size_t>(event.media));
					if (index < 0)
					{
						index = static_cast<int>(result.media.size());
						result.media.push_back(snapshot.media.at(static_cast<size_t>(event.media)));
					}
					event.media = index;
				}
				for (RenderSlot& slot : channel.slots)
				{
					remapSideChain(slot.sideChain);
					if (splitOutput(slot))
					{
						slot.splitLeft = channels.at(static_cast<size_t>(slot.splitLeft));
						slot.splitRight = channels.at(static_cast<size_t>(slot.splitRight));
					}
				}
				std::optional<RenderSlot>& instrumentSlot = channel.instrumentSlot;
				if (instrumentSlot.has_value())
					remapSideChain(instrumentSlot->sideChain);
				remapSideChain(channel.stripSideChain);
				if (channel.outputOf >= 0)
					channel.outputOf = channels.at(static_cast<size_t>(channel.outputOf));
				// The head-locked signal's source (pp. 861, 865) is another channel, and -1 when the render leaves it
				// out, as a send's destination is.
				if (channel.decoderSideChain >= 0)
					channel.decoderSideChain = channels.at(static_cast<size_t>(channel.decoderSideChain));
			}
			for (RenderVca& vca : result.vcas)
			{
				for (int& channel : vca.channels)
					channel = channels.at(static_cast<size_t>(channel));
				vca.channels.erase(std::remove(vca.channels.begin(), vca.channels.end(), -1), vca.channels.end());
			}
			return result;
		}

		// The first of the external effects and instruments that a render of one of objects from point holds, or null.
		// external: the slots of those that play. One is left out where no render would hold it. For each object that
		// is one on another path, or one on the rendered channel itself after the point; an external instrument is the
		// channel's source, so any render of the channel or of what it plays into holds it.
		const RenderSlot* hardwareSlot(const RenderSnapshot& snapshot, const std::set<ObjectId>& external,
			const std::vector<ObjectId>& objects, const std::string& point)
		{
			const RenderSlot* found = nullptr;
			if (external.empty())
				return found;
			for (const ObjectId object : objects)
			{
				const std::set<ObjectId> upstream = upstreamObjects(snapshot, {object});
				forEachSlot(snapshot,
					[&](ObjectId owner, const RenderSlot& slot)
					{
						const bool afterPoint =
							owner == object && point != "output" && (point == "source" || !slot.preFader);
						if (found == nullptr && !slot.bypass && external.count(slot.id) != 0 &&
							upstream.count(owner) != 0 && !afterPoint)
							found = &slot;
					});
				for (const RenderChannel& channel : snapshot.channels)
					if (found == nullptr && channel.instrumentSlot && !channel.instrumentSlot->bypass &&
						external.count(channel.instrumentSlot->id) != 0 && upstream.count(channel.id) != 0)
						found = &*channel.instrumentSlot;
			}
			return found;
		}

		// A bus or channel being exported.
		struct Target
		{
			ObjectId object = 0;
			ObjectId exported = 0; // the channel the file is of: object, or what plays into it alone
			std::string name;
			int node = -1;
			int channels = 0;
			int sourceChannels = 0;
			int firstChannel = 0;
			std::vector<int> order; // each file channel's source channel, if they aren't in the source's order
			std::string speaker;
			ChannelFormat format = ChannelFormat::None; // the file's
			std::vector<std::string> speakers;          // of the file's channels
			bool downmix = false;                       // the source's channels averaged, not its first alone
			float monoGain = 1.0F;
			fs::path path;
			fs::path part;
			fs::path ready;
			std::unique_ptr<Resampler> resampler;
			std::unique_ptr<AudioFileWriter> writer; // of the part file
			std::vector<float> block;                // interleaved
			std::vector<float> converted;
			std::shared_ptr<PreFaderTap> tap; // where its audio comes from when rendered from inside its strip
			bool silent = false;              // a channel whose last post-fader slot splits its output away
			uint64_t skip = 0;                // leading frames to leave out: before the range, and the path's latency
			uint64_t remaining = 0;           // frames of the range and tail still to write
			float peak = 0.0f;
			int64_t frames = 0;   // in the part file
			int64_t audible = 0;  // frames up to the last audible one
			bool created = false; // the file, which it removes if the export fails
		};

		const char* extensionOf(AudioFormat format)
		{
			switch (format)
			{
			case AudioFormat::Aiff:
				return ".aif";
			case AudioFormat::Flac:
				return ".flac";
			case AudioFormat::Mp3:
				return ".mp3";
			case AudioFormat::OggVorbis:
				return ".ogg";
			default:
				return ".wav";
			}
		}

		Json formatPresetSchema()
		{
			Json properties = Json::object();
			const Json exportProperties = mixdownParameters().at("properties");
			for (const char* key : {"format", "sampleRate", "sampleFormat", "channelMode", "broadcastWave", "ixml",
					 "waveExtensible", "rf64", "flacCompression", "mp3BitRate", "mp3HighQuality", "oggQuality", "tags"})
				properties[key] = exportProperties.at(key);
			return {{"type", "object"}, {"additionalProperties", false}, {"properties", properties},
				{"required", {"format", "sampleRate", "sampleFormat", "channelMode"}}};
		}

		Json formatPresetSettings(const Json& value)
		{
			const std::string problem = validate(value, formatPresetSchema());
			if (!problem.empty())
				throw std::invalid_argument(problem);
			try
			{
				checkMixdownFormat(value, value.at("sampleRate").get<double>());
			}
			catch (const CommandError& error)
			{
				throw std::invalid_argument(error.what());
			}
			return value;
		}

		void registerFormatPresets(Engine& engine)
		{
			struct FormatPreset
			{
				std::string name;
				Json rules;
			};
			static const std::vector<FormatPreset> none;
			static const settings::Format format{"mixdown-format-presets", 1,
				{{"mixdown.formatPresets", "The user's audio mixdown file format presets.", {{"type", "array"}},
					Json::array()}},
				{}};
			const auto presets = std::make_shared<RulePresets<FormatPreset>>(
				RulePresetKind<FormatPreset>{"mixdown.formatPresets", &format, "mixdown format preset",
					"mixdown.formatPresetsChanged", &none, [](const Json& value) { return value; },
					formatPresetSettings, "settings"},
				engine.profileDirectory());
			const auto object = [](Json properties, Json required = Json::array())
			{
				return Json{{"type", "object"}, {"additionalProperties", false}, {"properties", std::move(properties)},
					{"required", std::move(required)}};
			};
			const Json name = {{"type", "string"}, {"minLength", 1}};
			const Json presetSchema =
				object({{"name", name}, {"factory", {{"type", "boolean"}}}, {"settings", formatPresetSchema()}},
					{"name", "factory", "settings"});
			engine.registerCommand(
				{"mixdown.formatPresets", 1,
					"Lists the user's mixdown file format presets (reference manual pp. 1501-1502), each with name, "
					"factory (false), and settings: format, sampleRate, sampleFormat, channelMode and optional "
					"broadcastWave and ixml metadata, tags and format options as mixdown.export takes them. Apply a "
					"preset by "
					"passing its settings to "
					"mixdown.export with the wanted name, folder, channels and range. Presets belong to the user and "
					"active profile, not to a project. file is their settings file (null in memory), readOnly whether "
					"it is protected, and problems reports unreadable entries, which stay in the file.",
					object(Json::object()),
					object({{"presets", {{"type", "array"}, {"items", presetSchema}}},
							   {"file", {{"type", {"string", "null"}}}}, {"readOnly", {{"type", "boolean"}}},
							   {"problems", {{"type", "array"}, {"items", {{"type", "string"}}}}}},
						{"presets", "file", "readOnly", "problems"}),
					true},
				[presets](CommandContext&) { return presets->toJson(); });
			engine.registerCommand(
				{"mixdown.saveFormatPreset", 1,
					"Saves settings as the mixdown file format preset named name, replacing one of that name. "
					"Requires format, sampleRate, sampleFormat and channelMode; optional broadcastWave metadata is "
					"WAV-only, tags are for mp3 and ogg. Does not capture paths, ranges, channels, normalize or dither "
					"and does not change the project or start a render. The options of the format are included. "
					"Emits mixdown.formatPresetsChanged with the user's preset names.",
					object({{"name", name}, {"settings", formatPresetSchema()}}, {"name", "settings"}),
					object({{"preset", presetSchema}}, {"preset"}), false},
				[presets](CommandContext& context)
				{
					const Json& parameters = context.parameters();
					const FormatPreset preset{
						parameters.at("name").get<std::string>(), formatPresetSettings(parameters.at("settings"))};
					presets->save(preset);
					presets->announce(context);
					return Json{{"preset", presets->presetJson(preset, false)}};
				});
			engine.registerCommand(
				{"mixdown.renameFormatPreset", 1,
					"Renames a mixdown file format preset from name to newName without changing its settings. "
					"The new name must be nonempty and unused. No project change. "
					"Emits mixdown.formatPresetsChanged with the user's preset names.",
					object({{"name", name}, {"newName", name}}, {"name", "newName"}), object(Json::object()), false},
				[presets](CommandContext& context)
				{
					const Json& parameters = context.parameters();
					presets->rename(
						parameters.at("name").get<std::string>(), parameters.at("newName").get<std::string>());
					presets->announce(context);
					return Json::object();
				});
			engine.registerCommand(
				{"mixdown.removeFormatPreset", 1,
					"Removes a mixdown file format preset named name, including unreadable entries of that name. "
					"No change to the project. Emits mixdown.formatPresetsChanged with the user's preset names.",
					object({{"name", name}}, {"name"}), object(Json::object()), false},
				[presets](CommandContext& context)
				{
					presets->remove(context.parameters().at("name").get<std::string>());
					presets->announce(context);
					return Json::object();
				});
		}

		Json namingSchemeSchema()
		{
			return mixdownParameters().at("properties").at("namingScheme");
		}

		// A saved naming scheme (reference manual p. 1487) is what mixdown.export takes as namingScheme.
		Json namingSchemeValue(const Json& value)
		{
			const std::string problem = validate(value, namingSchemeSchema());
			if (!problem.empty())
				throw std::invalid_argument(problem);
			try
			{
				checkMixdownFormat({{"namingScheme", value}}, 48000.0);
			}
			catch (const CommandError& error)
			{
				throw std::invalid_argument(error.what());
			}
			return value;
		}

		void registerNamingSchemePresets(Engine& engine)
		{
			struct SchemePreset
			{
				std::string name;
				Json rules;
			};
			static const std::vector<SchemePreset> none;
			static const settings::Format format{"mixdown-naming-schemes", 1,
				{{"mixdown.namingSchemes", "The user's audio mixdown naming schemes.", {{"type", "array"}},
					Json::array()}},
				{}};
			const auto presets = std::make_shared<RulePresets<SchemePreset>>(
				RulePresetKind<SchemePreset>{"mixdown.namingSchemes", &format, "mixdown naming scheme",
					"mixdown.namingSchemesChanged", &none, [](const Json& value) { return value; }, namingSchemeValue,
					"scheme"},
				engine.profileDirectory());
			const auto object = [](Json properties, Json required = Json::array())
			{
				return Json{{"type", "object"}, {"additionalProperties", false}, {"properties", std::move(properties)},
					{"required", std::move(required)}};
			};
			const Json name = {{"type", "string"}, {"minLength", 1}};
			const Json presetSchema =
				object({{"name", name}, {"factory", {{"type", "boolean"}}}, {"scheme", namingSchemeSchema()}},
					{"name", "factory", "scheme"});
			engine.registerCommand(
				{"mixdown.namingSchemes", 1,
					"Lists the user's saved mixdown naming schemes (reference manual p. 1487), each with name, "
					"factory (false) and scheme, which is what mixdown.export takes as namingScheme. Schemes belong "
					"to the user and active profile, not to a project. file is their settings file (null in "
					"memory), readOnly whether it is protected, and problems reports unreadable entries, which stay "
					"in the file.",
					object(Json::object()),
					object({{"presets", {{"type", "array"}, {"items", presetSchema}}},
							   {"file", {{"type", {"string", "null"}}}}, {"readOnly", {{"type", "boolean"}}},
							   {"problems", {{"type", "array"}, {"items", {{"type", "string"}}}}}},
						{"presets", "file", "readOnly", "problems"}),
					true},
				[presets](CommandContext&) { return presets->toJson(); });
			engine.registerCommand(
				{"mixdown.saveNamingScheme", 1,
					"Saves scheme, in the form of mixdown.export's namingScheme, as the naming scheme named name, "
					"replacing one of that name (names are unique). Changes no project and starts no export. Emits "
					"mixdown.namingSchemesChanged with the user's scheme names.",
					object({{"name", name}, {"scheme", namingSchemeSchema()}}, {"name", "scheme"}),
					object({{"preset", presetSchema}}, {"preset"}), false},
				[presets](CommandContext& context)
				{
					const Json& parameters = context.parameters();
					const SchemePreset preset{
						parameters.at("name").get<std::string>(), namingSchemeValue(parameters.at("scheme"))};
					presets->save(preset);
					presets->announce(context);
					return Json{{"preset", presets->presetJson(preset, false)}};
				});
			engine.registerCommand(
				{"mixdown.removeNamingScheme", 1,
					"Removes the saved mixdown naming scheme named name, including an unreadable entry of that "
					"name. No change to the project. Emits mixdown.namingSchemesChanged with the user's scheme "
					"names.",
					object({{"name", name}}, {"name"}), object(Json::object()), false},
				[presets](CommandContext& context)
				{
					presets->remove(context.parameters().at("name").get<std::string>());
					presets->announce(context);
					return Json::object();
				});
		}

		FileFormat formatFrom(const Json& parameters, double projectRate)
		{
			FileFormat result;
			const std::string format = parameters.value("format", std::string("wav"));
			for (const auto& [name, value] : g_formats)
				if (format == name)
					result.format = value;
			const bool lossy = result.format == AudioFormat::Mp3 || result.format == AudioFormat::OggVorbis;
			const std::string samples = parameters.value("sampleFormat", std::string("int24"));
			constexpr std::array<std::pair<const char*, SampleFormat>, 5> names = {
				{{"int16", SampleFormat::Int16}, {"int24", SampleFormat::Int24}, {"int32", SampleFormat::Int32},
					{"float32", SampleFormat::Float32}, {"float64", SampleFormat::Float64}}};
			for (const auto& [name, value] : names)
				if (samples == name)
					result.sampleFormat = value;
			const bool floating =
				result.sampleFormat == SampleFormat::Float32 || result.sampleFormat == SampleFormat::Float64;
			require(!parameters.contains("cycleMarkers") || !parameters.contains("arrangerChains"),
				"an export takes cycleMarkers or arrangerChains, not both");
			require(parameters.value("processing", std::string("insertsAndStrip")) == "insertsAndStrip" ||
					parameters.value("point", std::string("output")) == "output",
				"an export takes processing or point, not both");
			require(result.format != AudioFormat::Aiff || !floating, "AIFF files take int16, int24 or int32 samples");
			require(result.format != AudioFormat::Flac || result.sampleFormat == SampleFormat::Int16 ||
					result.sampleFormat == SampleFormat::Int24,
				"FLAC files take int16 or int24 samples");
			result.sampleRate = parameters.value("sampleRate", projectRate);
			require(result.sampleRate >= g_lowestSampleRate && result.sampleRate <= g_highestSampleRate,
				"sampleRate must be from " + std::to_string(static_cast<int>(g_lowestSampleRate)) + " to " +
					std::to_string(static_cast<int>(g_highestSampleRate)) + " Hz");
			result.dither = parameters.value("dither", false) && !lossy &&
				(result.sampleFormat == SampleFormat::Int16 || result.sampleFormat == SampleFormat::Int24);
			if (const auto normalize = parameters.find("normalize"); normalize != parameters.end())
			{
				result.normalize = normalize->get<double>();
				require(*result.normalize >= -60.0 && *result.normalize <= 0.0, "normalize must be from -60 to 0 dB");
			}
			result.overwrite = parameters.value("conflicts", std::string("unique")) == "overwrite";
			result.channelMode = parameters.value("channelMode", std::string("interleaved"));
			require(result.format == AudioFormat::Wav ||
					(!parameters.contains("waveExtensible") && !parameters.contains("rf64")),
				"waveExtensible and rf64 apply only to WAV files");
			require(result.format == AudioFormat::Flac || !parameters.contains("flacCompression"),
				"flacCompression applies only to FLAC files");
			require(result.format == AudioFormat::Mp3 ||
					(!parameters.contains("mp3BitRate") && !parameters.contains("mp3HighQuality")),
				"mp3BitRate and mp3HighQuality apply only to MP3 files");
			require(result.format == AudioFormat::OggVorbis || !parameters.contains("oggQuality"),
				"oggQuality applies only to Ogg Vorbis files");
			require(lossy || !parameters.contains("tags"), "tags go into MP3 and Ogg Vorbis files only");
			result.waveExtensible = parameters.value("waveExtensible", true);
			result.rf64 = parameters.value("rf64", true);
			result.realTime = parameters.value("realTime", false);
			if (const auto scheme = parameters.find("namingScheme"); scheme != parameters.end())
			{
				NamingScheme naming;
				for (const Json& attribute : scheme->at("attributes"))
				{
					const std::string type = attribute.at("type").get<std::string>();
					const auto found =
						static_cast<size_t>(std::find_if(g_namingAttributes.begin(), g_namingAttributes.end(),
												[&type](const auto& candidate) { return type == candidate.first; }) -
							g_namingAttributes.begin());
					require(found < g_namingAttributes.size(), "the naming attribute " + type + " is unknown");
					const NamingScheme::Attribute kind = g_namingAttributes[found].second;
					const bool text = kind == NamingScheme::Attribute::FreeText;
					require(text == attribute.contains("text"),
						"freeText naming attributes need text, and only they have it");
					naming.attributes.emplace_back(kind, attribute.value("text", std::string()));
				}
				naming.separator = scheme->value("separator", naming.separator);
				naming.counterStart = scheme->value("counterStart", naming.counterStart);
				naming.digits = scheme->value("digits", naming.digits);
				result.naming = std::move(naming);
			}
			result.flacCompression = parameters.value("flacCompression", 5);
			require(result.flacCompression >= 0 && result.flacCompression <= 8, "flacCompression must be from 0 to 8");
			result.mp3BitRate = parameters.value("mp3BitRate", result.mp3BitRate);
			result.mp3HighQuality = parameters.value("mp3HighQuality", false);
			if (result.mp3HighQuality)
				result.sampleRate = mp3Rate(projectRate);
			result.oggQuality = parameters.value("oggQuality", result.oggQuality);
			if (const auto tags = parameters.find("tags"); tags != parameters.end())
			{
				const auto text = [&tags](const char* key) { return tags->value(key, std::string()); };
				result.tags = FileTags{text("title"), text("artist"), text("album"), text("year"), text("genre"),
					text("track"), text("comment")};
			}
			if (lossy)
			{
				try
				{
					checkWriteOptions(writeOptions(result, 1)); // the bit rate, the quality and the sample rate
				}
				catch (const AudioFileError& error)
				{
					throw CommandError(error.what());
				}
			}
			if (const auto chunk = parameters.find("broadcastWave"); chunk != parameters.end())
			{
				require(result.format == AudioFormat::Wav, "a Broadcast Wave chunk goes into WAV files only");
				result.broadcast =
					broadcastNow(chunk->value("description", std::string()), chunk->value("author", std::string()),
						chunk->value("reference", std::string()), chunk->value("timeReference", uint64_t{0}));
			}
			require(result.format == AudioFormat::Wav ||
					(!parameters.contains("markerChunk") && !parameters.contains("fileMarkers")),
				"a marker chunk goes into WAV files only");
			for (const Json& marker : parameters.value("fileMarkers", Json::array())) // markersOf's
				result.markers.push_back({marker.at("position").get<time::Samples>(),
					marker.at("length").get<time::Samples>(), marker.at("name").get<std::string>()});
			if (const auto chunk = parameters.find("ixml"); chunk != parameters.end())
			{
				require(result.format == AudioFormat::Wav || result.format == AudioFormat::Aiff,
					"an iXML chunk goes into WAV and AIFF files only");
				IxmlInfo& info = result.ixml.emplace();
				info.dualMono = chunk->value("dualMono", false);
				info.sampleRate = result.sampleRate;
				info.bits = bitsOf(result.sampleFormat);
				// What mixdownWork adds from the project.
				info.project = chunk->value("project", std::string());
				info.author = chunk->value("author", std::string());
				info.frameRate =
					time::frameRateFromName(chunk->value("frameRate", std::string())).value_or(time::g_fps25);
				info.timeReference = chunk->value("timeReference", uint64_t{0});
				if (chunk->contains("bpm"))
					info.tempo = chunk->at("bpm").get<double>();
				info.signature = chunk->value("signature", std::string());
			}
			const std::string after = parameters.value("afterExport", std::string("nothing"));
			require(
				after != "createNewProject" || result.format == AudioFormat::Wav || result.format == AudioFormat::Aiff,
				"a new project is made of uncompressed files: WAV or AIFF");
			require(!parameters.contains("poolFolder") || after == "insertToPool" || after == "createAudioTrack",
				"poolFolder goes with afterExport insertToPool or createAudioTrack");
			return result;
		}

		// A render point before the panner keeps the channel's own speaker arrangement.
		ChannelFormat mixdownFormat(const RenderSnapshot& snapshot, ObjectId object, const std::string& point)
		{
			for (const RenderBus& bus : snapshot.busses)
				if (bus.id == object)
					return bus.format;
			for (const RenderChannel& channel : snapshot.channels)
				if (channel.id == object)
				{
					const ChannelFormat panned = channel.panned;
					if ((point == "output" || point == "panner") && panned != ChannelFormat::None)
						return panned;
					return channel.format;
				}
			return ChannelFormat::None;
		}

		// A file name from a track or bus name: characters that some file systems refuse become _.
		std::string fileName(std::string name)
		{
			for (char& c : name)
				if (static_cast<unsigned char>(c) < 32 ||
					std::string_view(R"(<>:"/\|?*)").find(c) != std::string_view::npos)
					c = '_';
			return name;
		}

		// The file for name in folder: with unique, the first of "name.ext", "name (2).ext", ... that doesn't exist and
		// isn't taken by another file of this export.
		fs::path claim(const fs::path& folder, const std::string& name, const char* extension, bool overwrite,
			const std::set<fs::path>& taken, const MixdownFiles* batch)
		{
			for (int number = 1;; ++number)
			{
				const std::string suffix = number == 1 ? "" : " (" + std::to_string(number) + ")";
				const fs::path path = folder / fs::u8path(fileName(name) + suffix + extension);
				std::error_code error;
				if (taken.count(path) == 0 && (overwrite || !fs::exists(path, error)) &&
					(overwrite || batch == nullptr || !batch->contains(path)))
					return path;
			}
		}

		// The name of a bus or of a track's channel in project.get's project.
		std::optional<std::string> nameOf(const Json& project, ObjectId object)
		{
			for (const Json& bus : project.at("busses"))
				if (bus.at("id") == object)
					return bus.at("name").get<std::string>();
			for (const Json& track : project.at("tracks"))
				if (track.at("channel") == object)
					return track.at("name").get<std::string>();
			return std::nullopt;
		}

		// The ranges an export's settings name, in the project of project.get. An arranger chain's goes from its first
		// event's start for as long as its steps and their repeats play.
		std::vector<ExportRange> exportRanges(const Json& settings, const Json& project)
		{
			const auto find = [](const Json& objects, ObjectId id)
			{
				const auto found = std::find_if(
					objects.begin(), objects.end(), [id](const Json& object) { return object.at("id") == id; });
				return found == objects.end() ? nullptr : &*found;
			};
			std::vector<ExportRange> ranges;
			for (const ObjectId id : settings.value("cycleMarkers", std::vector<ObjectId>()))
			{
				const Json* marker = find(project.at("markers"), id);
				if (marker == nullptr || marker->at("type") != "cycle")
					throw CommandError("there is no cycle marker " + std::to_string(id));
				ranges.push_back({ExportRange::Kind::CycleMarker, id, marker->at("name").get<std::string>(),
					marker->at("number").get<int>(), marker->at("positionSamples").get<time::Samples>(),
					marker->at("endSamples").get<time::Samples>(), {}});
			}
			for (const ObjectId id : settings.value("arrangerChains", std::vector<ObjectId>()))
			{
				const Json* chain = find(project.at("arranger").at("chains"), id);
				if (chain == nullptr)
					throw CommandError("there is no arranger chain " + std::to_string(id));
				ExportRange range;
				range.kind = ExportRange::Kind::ArrangerChain;
				range.id = id;
				range.name = chain->at("name").get<std::string>();
				time::Samples length = 0;
				for (const Json& step : chain->at("steps"))
					if (const Json* event = find(project.at("arranger").at("events"), step.at("event").get<ObjectId>()))
					{
						const auto start = event->at("start").get<time::Samples>();
						if (length == 0)
							range.start = start;
						const auto end = std::max(event->at("endSamples").get<time::Samples>(), start + 1);
						for (int repeat = 0; repeat < step.at("repeats").get<int>(); ++repeat)
						{
							range.segments.push_back({start, end, length});
							length += end - start;
						}
					}
				require(length > 0, "the arranger chain " + range.name + " has no steps");
				range.end = range.start + length;
				ranges.push_back(std::move(range));
			}
			std::set<ObjectId> unique;
			for (const ExportRange& range : ranges)
				require(unique.insert(range.id).second, "the export names a range twice");
			if (ranges.empty())
				ranges.emplace_back();
			return ranges;
		}

		// The markers of the marker tracks as the files of range, which starts and ends where they do, have them.
		Json markersOf(const Json& project, const Json& tracks, const ExportRange& range, double ratio)
		{
			std::vector<FileSegment> segments = range.segments;
			if (segments.empty())
				segments.push_back({range.start, range.end, 0});
			std::vector<FileMarker> markers;
			for (const ObjectId id : tracks.get<std::set<ObjectId>>())
			{
				require(std::any_of(project.at("tracks").begin(), project.at("tracks").end(),
							[&id](const Json& track) { return track.at("id") == id && track.at("type") == "marker"; }),
					"there is no marker track " + std::to_string(id));
				for (const Json& marker : project.at("markers"))
				{
					if (marker.at("track") != id)
						continue;
					const auto position = marker.at("positionSamples").get<time::Samples>();
					const auto name = marker.at("name").get<std::string>();
					addFileMarkers(markers,
						{position,
							marker.at("type") == "cycle" ? marker.at("endSamples").get<time::Samples>() - position : 0,
							name.empty() ? marker.at("number").dump() : name},
						segments, ratio);
				}
			}
			Json result = Json::array();
			for (const FileMarker& marker : markers)
				result.push_back({{"position", marker.position}, {"length", marker.length}, {"name", marker.name}});
			return result;
		}

		bool completePath(const Json& settings)
		{
			return settings.value("processing", std::string()).rfind("completeSignalPath", 0) == 0;
		}

		// Copies project, the live one, for an export with these settings if its renders play something else: an
		// arranger chain or a channel's complete signal path. A copy rather than project.get's JSON parsed, which lacks
		// what isn't in the file: the parameters that the plugins reported, so their automation, and the editors'
		// solos (#3073) and track loops (#719).
		void copyFor(const Json& settings, const Project& project, std::shared_ptr<const Project>& document)
		{
			if (document || (!completePath(settings) && !settings.contains("arrangerChains")))
				return;
			document = std::make_shared<const Project>(project);
		}

		// What a render with request's parameters plays of a compiled project.
		RenderSnapshot requestedSnapshot(const RenderSnapshot& compiled, const Json& request)
		{
			RenderSnapshot result = renderSnapshot(compiled, request.at("channels").get<std::vector<ObjectId>>());
			if (request.value("arrangerChain", false))
			{
				// Quick export's and an arranger chain's render: the range follows the chain. Its repeats count, its
				// repeat modes don't (reference manual p. 1481), so nothing pauses or loops for good.
				auto chain = std::make_shared<ArrangerPlan>(*compiled.arranger);
				for (ArrangerPlanStep& step : chain->steps)
					step.mode = ArrangerRepeat::Normal;
				result.arranger = std::move(chain);
			}
			return result;
		}

		// The same of a project that isn't compiled yet, on any thread: with renderEvents the selected material alone,
		// isolated before compiling overlaps, MIDI and tails, with all that the tracks in keyTracks play, and nothing
		// that the tracks in silentTracks play themselves, but all MIDI parts of those in noteTracks. The other
		// parts of silentTracks are muted, not erased: compile looks up there whether Solo Editor soloes MIDI, which
		// silences the tracks that do play, also when every soloed part is on one that doesn't (#3073).
		RenderSnapshot requestedSnapshot(Project project, const Json& request, uint64_t revision)
		{
			const auto listed = [&request](const char* key)
			{ return request.contains(key) ? request.at(key).get<std::set<ObjectId>>() : std::set<ObjectId>(); };
			const bool select = request.contains("renderEvents");
			const std::set<ObjectId> selected = listed("renderEvents");
			const std::set<ObjectId> silent = listed("silentTracks");
			const std::set<ObjectId> notes = listed("noteTracks");
			const std::set<ObjectId> keys = listed("keyTracks");
			const auto selects = [&](ObjectId object, ObjectId track)
			{ return !select || selected.count(object) != 0 || keys.count(track) != 0; };
			for (auto it = project.audioEvents.begin(); it != project.audioEvents.end();)
				if (!selects(it->first, it->second.track) && selected.count(it->second.part) == 0)
					it = project.audioEvents.erase(it);
				else
					++it;
			for (auto it = project.midiParts.begin(); it != project.midiParts.end();)
				if (silent.count(it->second.track) == 0 && notes.count(it->second.track) == 0 &&
					!selects(it->first, it->second.track))
				{
					it = project.midiParts.erase(it);
				}
				else
				{
					if (silent.count(it->second.track) != 0 && notes.count(it->second.track) == 0)
						it->second.mute = true;
					++it;
				}
			RenderSnapshot result = requestedSnapshot(*compile(project, revision, nullptr, 0, notes), request);
			for (RenderChannel& channel : result.channels)
				if (silent.count(channel.track) != 0)
					channel.audioEvents.clear(); // also a freeze file's
			// event.bounce's events play where they do among the events that stay, and leave the auto fades out at the
			// range's start or end where the bounced event has them.
			const Json places = request.value("places", Json::object());
			for (RenderChannel& channel : result.channels)
				for (RenderAudioEvent& event : channel.audioEvents)
				{
					const auto found = places.find(std::to_string(event.id));
					if (found == places.end())
						continue;
					const auto [start, end, frame] = found->get<std::array<time::Samples, 3>>();
					event.place = RenderPlace{start, end, frame};
					if (request.value("liveStart", false) && start == request.at("start"))
						event.fadedIn = true;
					if (request.value("liveEnd", false) && end == request.at("end"))
						event.fadedOut = true;
				}
			return result;
		}

		// The file name, without extension, that a naming scheme gives a bus or channel: its number counts the busses
		// or the tracks with a channel, and its type is the track's type or "bus". File names from several attributes
		// skip the empty ones.
		std::string schemeStem(const NamingScheme& scheme, const Json& project, ObjectId object,
			const std::string& name, const std::string& channelName, const ExportRange& range, int64_t counter)
		{
			std::string type = "bus";
			int number = 0;
			bool isBus = false;
			for (const Json& bus : project.at("busses"))
			{
				++number;
				if (bus.at("id") == object)
				{
					isBus = true;
					break;
				}
			}
			if (!isBus)
			{
				number = 0;
				for (const Json& track : project.at("tracks"))
					if (track.value("channel", ObjectId{0}) != 0)
					{
						++number;
						if (track.at("channel") == object)
						{
							type = track.at("type").get<std::string>();
							break;
						}
					}
			}
			std::string digits = std::to_string(counter);
			if (digits.size() < static_cast<size_t>(scheme.digits))
				digits.insert(0, static_cast<size_t>(scheme.digits) - digits.size(), '0');
			std::string stem;
			for (const auto& [attribute, text] : scheme.attributes)
			{
				std::string part;
				switch (attribute)
				{
				case NamingScheme::Attribute::Name:
					part = name;
					break;
				case NamingScheme::Attribute::FreeText:
					part = text;
					break;
				case NamingScheme::Attribute::ChannelNumber:
					part = std::to_string(number);
					break;
				case NamingScheme::Attribute::ChannelType:
					part = type;
					break;
				case NamingScheme::Attribute::ChannelName:
					part = channelName;
					break;
				case NamingScheme::Attribute::ProjectName:
					part = project.value("name", std::string());
					break;
				case NamingScheme::Attribute::Counter:
					part = digits;
					break;
				case NamingScheme::Attribute::CycleMarkerName:
					if (range.kind == ExportRange::Kind::CycleMarker)
						part = range.name;
					break;
				case NamingScheme::Attribute::CycleMarkerId:
					if (range.kind == ExportRange::Kind::CycleMarker)
						part = std::to_string(range.number);
					break;
				}
				if (part.empty())
					continue;
				stem += (stem.empty() ? "" : scheme.separator) + part;
			}
			require(!stem.empty(), "the naming scheme gives an empty file name for " + channelName);
			return stem;
		}

		// The file name, without extension, of each channel of an export in each of its ranges, range by range.
		std::vector<std::string> exportStems(const std::optional<NamingScheme>& scheme, const Json& project,
			const std::string& name, const std::vector<ObjectId>& channels, const std::vector<ExportRange>& ranges)
		{
			std::vector<std::string> stems;
			for (const ExportRange& range : ranges)
				for (const ObjectId channel : channels)
				{
					const std::optional<std::string> found = nameOf(project, channel);
					if (!found)
						throw CommandError("there is no bus or channel " + std::to_string(channel));
					if (scheme)
					{
						stems.push_back(schemeStem(*scheme, project, channel, name, *found, range,
							scheme->counterStart + static_cast<int64_t>(stems.size())));
						continue;
					}
					std::string stem = channels.size() == 1 ? name : name + " - " + *found;
					if (ranges.size() > 1)
						stem += " - " + (range.name.empty() ? std::to_string(range.number) : range.name);
					stems.push_back(std::move(stem));
				}
			return stems;
		}

		// Second pass: the part file into the target's file, at gain, dithered, at most frames frames.
		void finish(Target& target, const FileFormat& format, int64_t frames, JobContext* job)
		{
			const std::unique_ptr<AudioFileReader> reader = AudioFileReader::open(target.part.u8string());
			WriteOptions options = writeOptions(format, target.channels);
			options.channelOrder = target.order;
			if (format.ixml)
			{
				IxmlInfo info = *format.ixml;
				info.track = target.name;
				info.speakers = target.speakers;
				options.ixml = ixmlDocument(info);
			}
			target.ready =
				createFreeFile(target.path.parent_path(), fs::u8path(target.path.filename().u8string() + ".writing"));
			const std::unique_ptr<AudioFileWriter> writer = AudioFileWriter::create(target.ready.u8string(), options);
			const float gain = format.normalize && target.peak > 0.0f
				? static_cast<float>(std::pow(10.0, *format.normalize / 20.0) / target.peak)
				: 1.0f;
			const bool dither = format.dither && target.channels <= dsp::g_maxChannels;
			dsp::Dither dsp;
			dsp.prepare(format.sampleRate, static_cast<uint32_t>(g_chunk));
			dsp.setParameter(dsp::Dither::Bits, format.sampleFormat == SampleFormat::Int16 ? 16.0 : 24.0);
			const auto channels = static_cast<size_t>(target.channels);
			std::vector<float> interleaved(g_chunk * channels);
			std::vector<float> planar(dither ? g_chunk * channels : 0);
			std::vector<float*> pointers(dither ? channels : 0);
			for (size_t c = 0; c < pointers.size(); ++c)
				pointers[c] = planar.data() + (c * g_chunk);
			for (int64_t done = 0; done < frames;)
			{
				if (job != nullptr)
				{
					job->checkCancelled();
					job->progress(0.8 + (0.19 * static_cast<double>(done) / static_cast<double>(frames)), target.name);
				}
				const size_t read =
					reader->read(interleaved.data(), std::min<size_t>(g_chunk, static_cast<size_t>(frames - done)));
				if (read == 0)
					break;
				if (gain != 1.0f)
					for (size_t i = 0; i < read * channels; ++i)
						interleaved[i] *= gain;
				if (dither)
				{
					for (size_t i = 0; i < read; ++i)
						for (size_t c = 0; c < channels; ++c)
							pointers[c][i] = interleaved[(i * channels) + c];
					dsp.process(pointers.data(), target.channels, 0, static_cast<uint32_t>(read));
					for (size_t i = 0; i < read; ++i)
						for (size_t c = 0; c < channels; ++c)
							interleaved[(i * channels) + c] = pointers[c][i];
				}
				writer->write(interleaved.data(), read);
				done += static_cast<int64_t>(read);
			}
			writer->close();
			if (job != nullptr)
				job->checkCancelled();
		}

		// Removes the part files and, unless the export is done, the files it wrote.
		struct Cleanup
		{
			std::vector<Target>& targets;
			bool done = false;

			Cleanup(const Cleanup&) = delete;
			Cleanup& operator=(const Cleanup&) = delete;
			~Cleanup()
			{
				std::error_code error;
				for (Target& target : targets)
				{
					target.writer.reset(); // closes a part file that is still open
					fs::remove(target.part, error);
					fs::remove(target.ready, error);
					if (!done && target.created)
						fs::remove(target.path, error);
				}
			}
		};
	}

	// Shows the levels of an export's private engine on the live engine's meters while it is alive. The private
	// engine's meters start where its range does (LevelMeter::startAfter).
	class AudioEngine::ShownExport
	{
	public:
		// opened is the live engine's m_opened when the export started: another project's meters stay as they are.
		ShownExport(AudioEngine& live, AudioEngine& renderer, bool main, uint64_t opened)
			: m_meters(live.m_exportMeters), m_renderer(renderer), m_main(main)
		{
			const std::scoped_lock lock(m_meters.mutex);
			if (m_meters.opened != opened)
				return;
			for (const auto& [id, state] : renderer.m_channelStates)
				m_meters.maxima.try_emplace(id);
			m_meters.renderer = &renderer;
			m_meters.main = main;
		}
		~ShownExport()
		{
			const std::scoped_lock lock(m_meters.mutex);
			if (m_meters.renderer != &m_renderer)
				return;
			m_meters.renderer = nullptr;
			for (const auto& [id, state] : m_renderer.m_channelStates)
				if (const auto kept = m_meters.maxima.find(id); kept != m_meters.maxima.end())
					keepMaxima(kept->second, state->meter.read());
			if (!m_main)
				return;
			keepMaxima(m_meters.mainMaxima, m_renderer.m_mainMeter.read());
			const LoudnessReading loudness = m_renderer.m_loudness.read();
			for (size_t c = 0; c < loudness.truePeakHold.size(); ++c)
				m_meters.truePeakHold[c] = std::max(m_meters.truePeakHold[c], loudness.truePeakHold[c]);
		}
		ShownExport(const ShownExport&) = delete;
		ShownExport& operator=(const ShownExport&) = delete;

	private:
		ExportMeters& m_meters;
		AudioEngine& m_renderer;
		bool m_main;
	};

	double realTimeDue(uint64_t done, uint64_t lead, double rate)
	{
		const uint64_t paced = std::min(lead, static_cast<uint64_t>(g_realTimeLeadSeconds * rate));
		const uint64_t unpaced = lead - paced;
		return done > unpaced ? static_cast<double>(done - unpaced) / rate : 0.0;
	}

	Json AudioEngine::mixdown(const Json& parameters, const Json& project, JobContext* job, MixdownFiles* batch,
		const std::function<void()>& started)
	{
		// Renders [start, end) and tail frames more of the targets, which have objects and paths, into their files:
		// what they output, or with point, what their channel's strip has there (render in place and freeze). It plays
		// from begin, at or before start, and leaves out what comes before start. The transport, its settings and the
		// device are as before afterwards.
		const auto exportRange = [this, job, batch, &project, &started](CommandContext& context,
									 std::vector<Target>& targets, time::Samples begin, time::Samples start,
									 time::Samples end, time::Samples tail, const FileFormat& format,
									 std::optional<RenderPoint> point)
		{
			require(m_device != nullptr && m_programs, "there is no audio device; set one with audio.setDevice");
			require(!m_transport.recording() && !m_transport.countingIn(), "stop recording first");
			const double projectRate = m_snapshots.latest().sampleRate;
			// The graph and its processors run at the device's rate, the events at the project's.
			require(m_device->format().sampleRate == projectRate,
				"the device runs at " + std::to_string(std::lround(m_device->format().sampleRate)) +
					" Hz, not at the project's sample rate of " + std::to_string(std::lround(projectRate)) +
					" Hz; set the device to the project's sample rate");
			std::map<ObjectId, std::shared_ptr<PreFaderTap>> taps;
			for (Target& target : targets)
			{
				if (point)
				{
					const std::vector<RenderChannel>& channels = m_snapshots.latest().channels;
					const auto channel = std::find_if(channels.begin(), channels.end(),
						[&target](const RenderChannel& candidate) { return candidate.id == target.object; });
					require(channel != channels.end(), target.name + " is a bus: only channels render from a point");
					// After the panner, in the format it makes: a mono channel's stereo on a stereo output.
					const ChannelFormat panned = channel->panned;
					target.sourceChannels = channelCount(
						*point == RenderPoint::Panner && panned != ChannelFormat::None ? panned : channel->format);
					// Every split file reads the same tap, which is filled only once per rendered channel.
					auto& tap = taps[target.object];
					if (!tap)
						tap = std::make_shared<PreFaderTap>(target.sourceChannels);
					target.tap = tap;
				}
				else
				{
					const graph::CompiledGraph& graph = m_programs->latest().graph;
					const std::vector<RenderChannel>& channels = m_snapshots.latest().channels;
					const auto channel = std::find_if(channels.begin(), channels.end(),
						[&target](const RenderChannel& candidate) { return candidate.id == target.object; });
					target.node = graph.find(target.object);
					target.sourceChannels = target.node >= 0 ? graph.outputChannels(target.node) : 0;
					if (channel != channels.end())
					{
						// The channel's output ends at its last post-fader slot; a split slot there routes its output
						// away, so the channel's own output is silence.
						const RenderSlot* lastPost = nullptr;
						for (const RenderSlot& slot : channel->slots)
							if (!slot.preFader)
								lastPost = &slot;
						if (lastPost != nullptr)
						{
							if (splitOutput(*lastPost))
							{
								target.silent = true;
								target.sourceChannels = channelCount(channelOutputFormat(*channel));
							}
							else
							{
								target.node = graph.find(lastPost->id);
								target.sourceChannels = target.node >= 0 ? graph.outputChannels(target.node) : 0;
							}
						}
					}
				}
				require(target.sourceChannels > 0, target.name + " has no audio");
				target.channels = target.sourceChannels;
				if (format.channelMode == "mono" || format.channelMode == "split")
					target.channels = 1;
				else if (format.channelMode == "leftRight")
					target.channels = 2;
				if (target.order.size() != static_cast<size_t>(target.channels))
					target.order.clear();
				target.downmix = target.downmix && target.sourceChannels > 1;
				target.monoGain = target.sourceChannels == 2
					? static_cast<float>(panGains(m_snapshots.latest().panLaw, 0.0).first)
					: 1.0F / static_cast<float>(target.sourceChannels);
			}
			Cleanup cleanup{targets};
			try
			{
				for (Target& target : targets)
				{
					target.part = createFreeFile(
						target.path.parent_path(), fs::u8path(target.path.filename().u8string() + ".part"));
					WriteOptions options;
					options.sampleFormat = SampleFormat::Float32;
					options.sampleRate = format.sampleRate;
					options.channels = target.channels;
					target.writer = AudioFileWriter::create(target.part.u8string(), options);
					target.resampler = std::make_unique<Resampler>(
						projectRate, format.sampleRate, target.channels, m_device->format().blockSize);
					target.block.resize(static_cast<size_t>(target.channels) * m_device->format().blockSize);
				}
				const auto write = [](Target& target)
				{
					const auto channels = static_cast<size_t>(target.channels);
					const size_t frames = target.converted.size() / channels;
					for (size_t i = 0; i < target.converted.size(); ++i)
					{
						const float level = std::abs(target.converted[i]);
						target.peak = std::max(target.peak, level);
						if (level >= g_audible)
							target.audible = target.frames + static_cast<int64_t>(i / channels) + 1;
					}
					target.writer->write(target.converted.data(), frames);
					target.frames += static_cast<int64_t>(frames);
					target.converted.clear();
				};

				// Rendered as by transport.locate, transport.play and audio.render, without cycle, pre-roll, punch
				// in or out and the click.
				const bool running = m_device->running();
				if (running)
					stopDevice();
				const TransportSettings settings = m_transport.settings();
				const time::Samples cursor = m_transport.position();
				const bool playing = m_transport.playing();
				TransportSettings plain = settings;
				plain.cycle = plain.preRoll = plain.postRoll = plain.punchIn = plain.punchOut = false;
				plain.returnToStart = plain.metronome = false;
				plain.startMode = StartMode::Cursor;
				// Plugins render offline, so a host process waits for their blocks as long as they take.
				// A real-time export keeps them in real-time mode, for plugins that need time to settle (p. 1485).
				const auto offline = [this, &format](bool on)
				{
					if (m_slots)
						m_slots->setProcessMode(on && !format.realTime && !m_hardware ? plugin::ProcessMode::Offline
																					  : plugin::ProcessMode::Realtime);
				};
				// The strips of channels rendered from a point leave their audio in the targets' taps.
				const auto tap = [this, &targets, point](bool on)
				{
					if (!point)
						return;
					m_renderTaps.clear();
					for (const Target& target : targets)
						if (on)
							m_renderTaps[target.object] = {*point, target.tap};
					// A render from a point starts from silence: it doesn't take over the lines that played last.
					rebuild(false);
				};
				const auto restore = [&]
				{
					tap(false);
					offline(false);
					sent(m_transport.stop());
					sent(m_transport.set(settings));
					// No cue: this engine is a job's own and plays nothing more, and a cue would open the files at the
					// cursor, on a disk that may have stopped answering (#3193).
					sent(m_transport.locate(cursor));
					if (running)
						startDevice();
					if (playing)
						context.emit("transport.changed", transportStatus());
				};
				try
				{
					offline(true);
					tap(true);
					sent(m_transport.set(plain));
					if (playing)
						sent(m_transport.stop());
					cue(begin, false, m_device->format().blockSize, true);
					sent(m_transport.locate(begin));
					play();
					const graph::CompiledGraph& graph = m_programs->latest().graph;
					const RenderSnapshot& renderedSnapshot = m_snapshots.latest();
					// What the strip's modules add in the channel's own node.
					const auto sectionLatency = [&](const RenderChannel& channel) -> uint32_t
					{
						if (stripBeforeInserts(channel))
							return 0;
						const bool lookAhead = channel.sections.limiter.on ||
							std::any_of(channel.automation.begin(), channel.automation.end(),
								[](const RenderAutomationLane& lane)
								{
									return lane.target ==
										AutomationTarget{
											AutomationTargetType::Strip, StripParameter::LimiterOn, 0, 0, 0};
								});
						const auto state = m_channelStates.find(channel.id);
						return state != m_channelStates.end() ? state->second->sections.latency(lookAhead) : 0;
					};
					// How late a channel's audio is before its inserts, where the sections' latency hasn't come yet.
					const auto latencyBeforeInserts = [&](const RenderChannel& channel) -> uint32_t
					{
						const int node = graph.find(channel.id);
						// A source node of its own isn't late, but the channel's node can wait for more than the
						// inserts: for the strip's side-chain sources.
						if (const int source = sourceNode(channel.id); source != node)
							return graph.pathLatency(source);
						const uint32_t path = graph.pathLatency(node);
						return path - std::min(path, sectionLatency(channel));
					};
					const auto lead = static_cast<uint64_t>(start - begin);
					uint32_t longestLatency = 0;
					for (Target& target : targets)
					{
						uint32_t latency = 0;
						if (point)
						{
							const auto channel = std::find_if(renderedSnapshot.channels.begin(),
								renderedSnapshot.channels.end(),
								[&target](const RenderChannel& candidate) { return candidate.id == target.object; });
							require(channel != renderedSnapshot.channels.end(),
								target.name + " is a bus: only channels render from a point");
							const int channelNode = graph.find(target.object);
							const uint32_t sections = sectionLatency(*channel);
							switch (*point)
							{
							case RenderPoint::Source:
								latency = latencyBeforeInserts(*channel);
								break;
							case RenderPoint::Inserts:
								latency =
									graph.pathLatency(channelNode) - std::min(graph.pathLatency(channelNode), sections);
								break;
							case RenderPoint::Strip:
							case RenderPoint::Fader:
							case RenderPoint::Panner:
								latency = graph.pathLatency(channelNode);
								break;
							}
						}
						else
						{
							// The node the file is taken from: behind the post-fader slots, whose latency counts too.
							latency = target.node >= 0 ? graph.pathLatency(target.node) : 0;
						}
						target.skip = lead + latency;
						target.remaining = static_cast<uint64_t>(end - start + tail);
						longestLatency = std::max(longestLatency, latency);
					}
					if (started)
					{
						// The private engine's meters measure the range as its files have it: each starts where the
						// range reaches the point it measures.
						const bool input = m_meterPosition == MeterPosition::Input;
						for (const auto& [id, state] : m_channelStates)
						{
							int node = graph.find(id);
							const int source = sourceNode(id);
							if (node < 0)
								node = source; // a VCA fader's meter
							if (node < 0)
								continue;
							// Behind the limiter's look-ahead whatever the meters' position, so that its gain for what
							// comes before the range stays out, but before an output bus's post-fader inserts.
							const auto fader = m_busFaderNodes.find(id);
							state->sections.reductions().startAfter(
								lead + graph.pathLatency(fader != m_busFaderNodes.end() ? fader->second : node));
							if (input && source >= 0)
								node = source; // what an output bus's inserts come after (#2911)
							state->meter.startAfter(
								lead + (input ? graph.inputLatency(node) : graph.pathLatency(node)));
						}
						if (input) // a channel's source and inserts come before its strip's node or in it
							for (const RenderChannel& channel : renderedSnapshot.channels)
								if (const auto state = m_channelStates.find(channel.id); state != m_channelStates.end())
									state->second->meter.startAfter(lead + latencyBeforeInserts(channel));
						const int mainNode = m_programs->latest().mainNode;
						const uint64_t main = lead + (mainNode >= 0 ? graph.pathLatency(mainNode) : 0);
						m_mainMeter.startAfter(main);
						m_loudness.startAfter(main);
					}
					uint64_t done = 0;
					const uint64_t total = lead + static_cast<uint64_t>(end - start + tail) + longestLatency;
					auto began = std::chrono::steady_clock::now();
					bool starts = static_cast<bool>(started);
					const auto startBefore = [&](uint64_t next) // the end of the next block
					{
						if (starts && next > lead)
						{
							starts = false;
							started();
						}
					};
					startBefore(m_device->format().blockSize);
					render(total,
						[&](uint32_t frames)
						{
							// A plugin that failed in the block just rendered outputs silence from there on: the
							// file would have it without a word, so the job fails instead.
							const std::vector<uint64_t> failed =
								m_slots ? m_slots->failedSlots() : std::vector<uint64_t>();
							if (!failed.empty())
								throw CommandError("the plugin " + slotName(project, failed.front()) +
									" failed during the render, so the files would have silence in its place");
							if (job != nullptr)
							{
								job->checkCancelled();
								job->progress(
									0.8 * static_cast<double>(done) / static_cast<double>(total), "Rendering audio");
							}
							done += frames;
							startBefore(done + m_device->format().blockSize);
							// Real time: a block is ready when its last frame would have played, so the export takes
							// as long as playback does; the clock starts where the paced part does. Cancelling stops
							// the wait. Through external hardware the device sets the pace instead.
							if (format.realTime && !m_hardware)
							{
								const double seconds = realTimeDue(done, lead, projectRate);
								if (seconds == 0.0)
									began = std::chrono::steady_clock::now();
								const auto due = began +
									std::chrono::duration_cast<std::chrono::steady_clock::duration>(
										std::chrono::duration<double>(seconds));
								while (std::chrono::steady_clock::now() < due)
								{
									if (job != nullptr)
										job->checkCancelled();
									std::this_thread::sleep_for(std::min<std::chrono::steady_clock::duration>(
										due - std::chrono::steady_clock::now(), std::chrono::milliseconds(20)));
								}
							}
							for (Target& target : targets)
							{
								const auto from = static_cast<uint32_t>(std::min<uint64_t>(target.skip, frames));
								target.skip -= from;
								if (from >= frames)
									continue;
								const auto count =
									static_cast<uint32_t>(std::min<uint64_t>(frames - from, target.remaining));
								if (count == 0)
									continue;
								target.remaining -= count;
								const auto channels = static_cast<size_t>(target.channels);
								const auto audio = [&](int c)
								{
									if (target.tap)
										return target.tap->channel(c);
									return target.node >= 0 ? graph.audio(target.node)[c] : nullptr;
								};
								if (target.downmix)
								{
									std::fill_n(target.block.data(), count, 0.0F);
									if (!target.silent)
										for (int c = 0; c < target.sourceChannels; ++c)
										{
											const float* source = audio(c) + from;
											for (uint32_t i = 0; i < count; ++i)
												target.block[i] += source[i];
										}
									for (uint32_t i = 0; i < count; ++i)
										target.block[i] *= target.monoGain;
								}
								else if (target.silent)
								{
									std::fill_n(target.block.data(), count * channels, 0.0F);
								}
								else
								{
									for (size_t c = 0; c < channels; ++c)
									{
										const int sourceChannel = target.order.empty()
											? target.firstChannel + static_cast<int>(c)
											: target.order.at(c);
										const float* source = audio(sourceChannel) + from;
										for (uint32_t i = 0; i < count; ++i)
											target.block[(i * channels) + c] = source[i];
									}
								}
								target.resampler->process(target.block.data(), count, target.converted);
								write(target);
							}
						});
				}
				catch (...)
				{
					restore();
					throw;
				}
				restore();

				const int64_t length = Resampler::outputLength(end - start, projectRate, format.sampleRate);
				Json files = Json::array();
				for (Target& target : targets)
				{
					target.resampler->finish(target.converted);
					write(target);
					target.writer->close();
					target.writer.reset();
					const int64_t frames = tail > 0 ? std::max(length, target.audible) : target.frames;
					finish(target, format, frames, job);
					files.push_back({{"channel", target.exported}, {"name", target.name},
						{"path", fs::absolute(target.path).u8string()}, {"frames", frames},
						{"format", formatName(target.format)}});
					if (!target.speaker.empty())
						files.back()["speaker"] = target.speaker;
				}
				// Before the first file is replaced, so that a power loss or a failing flush doesn't cost the old ones.
				if (format.overwrite)
					for (const Target& target : targets)
						files::flushToDisk(target.ready);
				if (job != nullptr)
					job->checkCancelled();
				if (batch != nullptr)
				{
					for (Target& target : targets)
					{
						batch->stage(target.path, target.ready, target.created);
						target.ready.clear();
						target.created = false;
					}
				}
				else
				{
					for (const Target& target : targets)
					{
						// Once publication begins this job completes; cancellation is checked before it.
						if (format.overwrite || target.created)
						{
							std::error_code error;
							fs::remove(target.path, error);
						}
						fs::rename(target.ready, target.path);
					}
				}

				cleanup.done = true;
				return Json{{"files", std::move(files)}};
			}
			catch (const AudioFileError& error)
			{
				throw CommandError(std::string("can't write the mixdown: ") + error.what());
			}
		};

		CommandContext context(parameters);
		{
			const RenderSnapshot& snapshot = m_snapshots.latest();
			const FileFormat format = formatFrom(parameters, snapshot.sampleRate);
			const time::Samples start = parameters.value("start", m_transport.settings().left);
			const time::Samples end = parameters.value("end", m_transport.settings().right);
			require(end > start, "the range is empty: end must be after start");
			std::vector<ObjectId> objects;
			if (const auto channels = parameters.find("channels"); channels != parameters.end())
				objects = channels->get<std::vector<ObjectId>>();
			else
				for (const RenderBus& bus : snapshot.busses)
					if (bus.mainMix)
						objects.push_back(bus.id);
			require(!objects.empty(), "there is no main mix; give channels");
			const std::set<ObjectId> unique(objects.begin(), objects.end());
			require(unique.size() == objects.size(), "channels names a channel twice");

			const fs::path folder = fs::u8path(parameters.at("folder").get<std::string>());
			const std::string name = parameters.value("name", std::string());
			const auto path = parameters.find("path"); // mixdown.quickExport's file, the one target's
			const std::string from = parameters.value("point", std::string("output"));
			std::vector<Target> targets;
			std::set<fs::path> taken;
			// exportWork's: the channel each of channels is a file of, with the file's name without its extension.
			const Json exports = parameters.value("exports", Json::array());
			size_t position = 0;
			for (const ObjectId object : objects)
			{
				const ObjectId exported = exports.empty() ? object : exports.at(position).at("channel").get<ObjectId>();
				const std::optional<std::string> found = nameOf(project, exported);
				if (!found)
					throw CommandError("there is no bus or channel " + std::to_string(exported));
				const ChannelFormat source = mixdownFormat(snapshot, object, from);
				const auto& layout = speakers(source);
				const size_t count = format.channelMode == "split" ? layout.size() : 1;
				for (size_t c = 0; c < count; ++c)
				{
					Target target;
					target.object = object;
					target.exported = exported;
					target.name = *found;
					// The first component of Ambisonics is the whole sound field without directions.
					target.downmix = format.channelMode == "mono" && ambisonicsOrder(source) == 0;
					std::string stem = exports.empty() ? name : exports.at(position).at("stem").get<std::string>();
					if (format.format == AudioFormat::OggVorbis && format.channelMode == "interleaved")
						target.order = vorbisOrder(layout);
					if (format.channelMode == "split")
					{
						target.firstChannel = static_cast<int>(c);
						target.speaker = speakerName(layout[c]);
						stem += "-" + target.speaker;
					}
					if (format.channelMode == "split" || format.channelMode == "mono")
						target.format = ChannelFormat::Mono;
					else
						target.format = format.channelMode == "leftRight" ? ChannelFormat::Stereo : source;
					if (format.channelMode == "split")
						target.speakers = {target.speaker};
					else
						for (const Speaker speaker : speakers(target.format))
							target.speakers.emplace_back(speakerName(speaker));
					target.path = path != parameters.end()
						? fs::u8path(path->get<std::string>())
						: claim(folder, stem, extensionOf(format.format), format.overwrite, taken, batch);
					taken.insert(target.path);
					targets.push_back(std::move(target));
				}
				++position;
			}
			std::optional<RenderPoint> point;
			if (from == "source")
				point = RenderPoint::Source;
			else if (from == "inserts")
				point = RenderPoint::Inserts;
			else if (from == "strip")
				point = RenderPoint::Strip;
			else if (from == "fader")
				point = RenderPoint::Fader;
			else if (from == "panner")
				point = RenderPoint::Panner;
			const auto tail =
				static_cast<time::Samples>(std::llround(parameters.value("tail", 0.0) * snapshot.sampleRate));
			std::error_code error;
			if (!folder.empty())
				fs::create_directories(folder, error);
			require(!error, "can't create the folder " + folder.u8string() + ": " + error.message());
			Cleanup reserved{targets};
			for (Target& target : targets)
			{
				if (!format.overwrite)
				{
					target.path = createFreeFile(folder, target.path.filename());
					target.created = true;
				}
				else if (batch != nullptr)
				{
					// Reserve new overwrite names too, so later entries see native case/normalization aliases.
					target.created = static_cast<bool>(detail::openFile(target.path.u8string(), "wbx"));
				}
			}
			// With leadIn from the project's start, so that the files have what still sounds from before the range and
			// every free-running state as an export from 0 has them (reference manual p. 1490): nothing tells how far
			// back either reaches. An arranger chain plays its steps, not the timeline before the range.
			const bool fromZero = parameters.value("leadIn", false) && !snapshot.arranger->plays();
			// Through external hardware all of it takes its time, so it starts at most as far ahead as a real-time
			// export is paced, as playback does there: what sounds from further back is left out.
			time::Samples begin = fromZero ? std::min<time::Samples>(start, 0) : start;
			if (m_hardware)
				begin = std::max(begin,
					start - static_cast<time::Samples>(std::llround(g_realTimeLeadSeconds * snapshot.sampleRate)));
			Json result = exportRange(context, targets, begin, start, end, tail, format, point);
			reserved.done = true;
			return result;
		}
	}
	std::set<ObjectId> AudioEngine::externalHardware(const RenderSnapshot& snapshot) const
	{
		std::set<ObjectId> external;
		if (!m_slots)
			return external;
		const auto plays = [this](ObjectId slot)
		{ return m_slots->status(slot) == "active" || m_slots->status(slot) == "loading"; };
		forEachSlot(snapshot,
			[&](ObjectId /*owner*/, const RenderSlot& slot)
			{
				if (slot.active && externalEffectName(slot.plugin) && plays(slot.id))
					external.insert(slot.id);
			});
		for (const RenderChannel& channel : snapshot.channels)
			if (channel.instrumentSlot && externalInstrumentName(channel.instrumentSlot->plugin) && plays(channel.id))
				external.insert(channel.instrumentSlot->id);
		return external;
	}

	void AudioEngine::requireHardware(const RenderSnapshot& snapshot, const Json& project,
		const std::vector<ObjectId>& objects, const std::string& point) const
	{
		if (playsHardware())
			return;
		const RenderSlot* slot = hardwareSlot(snapshot, externalHardware(snapshot), objects, point);
		if (slot == nullptr)
			return;
		const bool instrument = externalInstrumentName(slot->plugin).has_value();
		throw CommandError(slotName(project, slot->id) +
			(instrument ? " is an external instrument, which " : " is an external effect, which ") +
			"renders in real time through the audio device: start the device");
	}

	std::shared_ptr<const Project> AudioEngine::throughInstruments(const std::vector<ObjectId>& channels) const
	{
		const RenderSnapshot& live = m_snapshots.latest();
		if (std::none_of(live.channels.begin(), live.channels.end(), [](const RenderChannel& channel)
				{ return channel.instrumentSlot && externalInstrumentName(channel.instrumentSlot->plugin); }))
			return nullptr;
		Project routed = m_project();
		if (!playThroughInstruments(routed, channels,
				hardwarePorts(m_settings.value("audio.externalInstruments"), m_settings.value("midi.devices")), &live))
			return nullptr;
		return std::make_shared<const Project>(std::move(routed));
	}

	Jobs::Work AudioEngine::previewWork(
		double seconds, std::optional<time::Samples> start, const Json& project, bool waiting)
	{
		const PreviewRange range = previewRange(seconds, start);
		const RenderSnapshot& snapshot = m_snapshots.latest();
		if (hardwareSlot(snapshot, externalHardware(snapshot), {range.bus}, "output") == nullptr)
			return {};
		require(!waiting || m_device->running(),
			"the preview plays through external hardware in real time: start the device");
		const auto folder = std::make_shared<RenderFolder>("preview");
		return [folder,
				   work = mixdownWork(
					   {{"folder", folder->path()}, {"name", "preview"}, {"channels", {range.bus}},
						   {"start", range.from}, {"end", range.from + range.length}, {"sampleFormat", "float32"}},
					   project)](JobContext& job) { return Json{{"path", work(job).at("files").at(0).at("path")}}; };
	}

	// What an export's renders take from the live engine, once, when it starts: they play the project as it is then,
	// whatever is edited while they run.
	struct AudioEngine::MixdownStart
	{
		Json project; // of project.get's, what nameOf and slotName read
		Json settings;
		// The slots of the plugins that play live, and of those still loading, which will (#725): the renders need
		// them. And which of them are external hardware, which only the renders that hold it play, in real time.
		std::set<ObjectId> activeSlots;
		std::set<ObjectId> external;
		std::optional<HardwareRender::Setup> hardware; // if there are any
		// The renders' plugins are new instances, which get what the live ones hold now (#2937).
		plugins::SlotInstances::PendingStates states;
		plugins::HostManager* hosts = nullptr;
		SampleLoader* samples = nullptr;
		std::unique_ptr<SampleLoader::Lease> lease; // keeps the snapshot's sample reads alive through completion
		std::chrono::milliseconds sampleWait{0};
		std::chrono::milliseconds streamWait{0};
		Playback::OpenFile openFile;
		WarpLoader::Stretch warpStretch;
		plugins::SlotInstances::Factory factory;
		// A real-time export runs the plugins in real-time mode but never writes a late block as silence.
		plugins::SlotInstances::RemoteFactory remote;
		MidiChase chase;
		uint32_t blockSize = 0;
		AudioEngine* live = nullptr; // whose meters show the render, if any
		AudioEngine* engine = nullptr;
		uint64_t opened = 0;
	};

	Json AudioEngine::mixdownRequest(const Json& parameters, const Json& project) const
	{
		require(m_device != nullptr && m_programs, "there is no audio device; set one with audio.setDevice");
		require(!m_transport.recording() && !m_transport.countingIn(), "stop recording first");
		const RenderSnapshot& snapshot = m_snapshots.latest();
		require(m_device->format().sampleRate == snapshot.sampleRate,
			"the device runs at " + std::to_string(std::lround(m_device->format().sampleRate)) +
				" Hz, not at the project sample rate of " + std::to_string(std::lround(snapshot.sampleRate)) + " Hz");
		const FileFormat format = formatFrom(parameters, snapshot.sampleRate);
		Json request = parameters;
		request["start"] = parameters.value("start", m_transport.settings().left);
		// Where the file starts, in samples since midnight at the file's rate.
		const double seconds =
			(request.at("start").get<double>() / snapshot.sampleRate) + project.value("startTime", 0.0);
		const int64_t timeReference = std::llround(std::max(seconds, 0.0) * format.sampleRate);
		if (const auto chunk = request.find("broadcastWave"); chunk != request.end())
		{
			// The preferences' strings by default (reference manual p. 1615).
			chunk->emplace("description", m_settings.get(settings::g_audioBroadcastDescription));
			chunk->emplace("author", m_settings.get(settings::g_audioBroadcastAuthor));
			chunk->emplace("reference", m_settings.get(settings::g_audioBroadcastReference));
			(*chunk)["timeReference"] = timeReference;
		}
		if (const auto chunk = request.find("ixml"); chunk != request.end())
		{
			(*chunk)["project"] = project.at("name");
			(*chunk)["author"] = m_settings.get(settings::g_audioBroadcastAuthor);
			(*chunk)["frameRate"] = project.at("frameRate");
			(*chunk)["timeReference"] = timeReference;
			if (chunk->value("tempo", false))
			{
				// ponytail: the tempo where the file starts; the iXML fields hold one, so later changes are left out.
				const time::Ticks at =
					snapshot.tempo.toTicks(request.at("start").get<time::Samples>(), snapshot.sampleRate);
				const time::TimeSignature signature = snapshot.signatures.signatureAt(at);
				(*chunk)["bpm"] = snapshot.tempo.bpmAt(at);
				(*chunk)["signature"] =
					std::to_string(signature.numerator) + "/" + std::to_string(signature.denominator);
			}
		}
		request["end"] = parameters.value("end", m_transport.settings().right);
		require(request.at("end").get<int64_t>() > request.at("start").get<int64_t>(),
			"the range is empty: end must be after start");
		std::vector<ObjectId> objects;
		if (request.contains("channels"))
			objects = request.at("channels").get<std::vector<ObjectId>>();
		else
			for (const auto& bus : snapshot.busses)
				if (bus.mainMix)
					objects.push_back(bus.id);
		require(!objects.empty(), "there is no main mix; give channels");
		const std::set<ObjectId> unique(objects.begin(), objects.end());
		require(unique.size() == objects.size(), "channels names a channel twice");
		const std::string point = request.value("point", std::string("output"));
		const bool fromPoint = point != "output";
		for (const auto object : objects)
		{
			const std::optional<std::string> name = nameOf(project, object);
			require(name.has_value(), "there is no bus or channel " + std::to_string(object));
			const int node = m_programs->latest().graph.find(object);
			require(node >= 0 && m_programs->latest().graph.outputChannels(node) > 0, "channel has no audio");
			// Before the job creates the folder (#725).
			require(!fromPoint ||
					std::any_of(snapshot.channels.begin(), snapshot.channels.end(),
						[object](const RenderChannel& channel) { return channel.id == object; }),
				name.value_or("") + " is a bus: only channels render from a point");
			const auto& layout = speakers(mixdownFormat(snapshot, object, point));
			require(format.channelMode != "leftRight" ||
					(layout.size() >= 2 && layout[0] == Speaker::L && layout[1] == Speaker::R),
				name.value_or("") + " has no left and right speakers");
			checkFileChannels(request, static_cast<int>(layout.size()), name.value_or(""));
		}
		request["channels"] = objects;
		return request;
	}

	std::shared_ptr<const AudioEngine::MixdownStart> AudioEngine::mixdownStart(
		const RenderSnapshot& snapshot, const Json& request, const Json& project)
	{
		auto start = std::make_shared<MixdownStart>();
		for (const char* key : {"busses", "tracks", "channels", "slots"})
			start->project[key] = project.at(key);
		start->settings = m_settings.values();
		std::set<std::string> paths;
		std::vector<ObjectId> hosted;
		const auto add = [&](ObjectId slot, bool plays)
		{
			hosted.push_back(slot);
			if (plays && m_slots && (m_slots->status(slot) == "active" || m_slots->status(slot) == "loading"))
				start->activeSlots.insert(slot);
		};
		for (const RenderChannel& channel : snapshot.channels)
			for (const std::string& path : channel.samples)
				if (!path.empty())
					paths.insert(path);
		for (const RenderChannel& channel : snapshot.channels)
			if (channel.instrumentSlot)
				add(channel.instrumentSlot->id, true);
		forEachSlot(snapshot, [&add](ObjectId /*owner*/, const RenderSlot& slot) { add(slot.id, slot.active); });
		start->external = externalHardware(snapshot);
		if (!start->external.empty())
			start->hardware = hardwareSetup(snapshot);
		start->states = saveSlotStates(hosted);
		start->hosts = &m_engine->pluginHosts();
		start->samples = &m_sampleLoader;
		start->lease = std::make_unique<SampleLoader::Lease>(m_sampleLoader, std::move(paths));
		start->sampleWait = m_offlineSampleWait.load();
		start->streamWait = m_offlineStreamWait.load();
		start->openFile = m_openFile;
		start->warpStretch = m_warps.stretch();
		start->factory = m_renderPluginFactory;
		start->remote = remoteFactory(request.value("realTime", false) || start->hardware.has_value());
		start->chase = m_chase;
		start->blockSize = m_device->format().blockSize;
		// Real Time Export always updates the meters (p. 1486).
		if (request.value("updateDisplay", false) || request.value("realTime", false))
			start->live = this;
		start->engine = this;
		start->opened = m_opened;
		return start;
	}

	Json AudioEngine::renderMixdown(
		const MixdownStart& start, const Json& request, RenderSnapshot snapshot, MixdownFiles* batch, JobContext& job)
	{
		do
			job.checkCancelled();
		while (!start.states.wait(std::chrono::milliseconds(50)));
		useLiveStates(snapshot, start.states.get());
		std::set<ObjectId> needed;
		for (const RenderChannel& channel : snapshot.channels)
			if (channel.instrumentSlot)
				needed.insert(channel.instrumentSlot->id);
		forEachSlot(snapshot, [&needed](ObjectId /*owner*/, const RenderSlot& slot) { needed.insert(slot.id); });
		const std::shared_ptr<HardwareRender> hardware = start.hardware &&
				hardwareSlot(snapshot, start.external, request.at("channels").get<std::vector<ObjectId>>(),
					request.value("point", std::string("output"))) != nullptr
			? std::make_shared<HardwareRender>(*start.hardware)
			: nullptr;
		const double sampleRate = snapshot.sampleRate;
		const bool main = std::any_of(
			snapshot.busses.begin(), snapshot.busses.end(), [](const RenderBus& bus) { return bus.mainMix; });
		rt::SnapshotPublisher<RenderSnapshot> snapshots(std::make_unique<RenderSnapshot>(std::move(snapshot)));
		settings::Store settings(settings::userFormat());
		settings.set(start.settings);
		std::vector<std::unique_ptr<audio::Backend>> backends;
		backends.push_back(std::make_unique<audio::DummyBackend>());
		AudioEngine renderer(snapshots, settings, std::move(backends),
			hardware ? hardware->midiBackends() : std::vector<std::unique_ptr<gnubase::midi::Backend>>());
		renderer.m_hardware = hardware;
		renderer.m_hardwareEngine = start.engine;
		renderer.m_renderSamples = start.samples;
		renderer.m_renderJob = &job;
		renderer.setOfflineSampleWait(start.sampleWait);
		renderer.setOfflineStreamWait(start.streamWait);
		renderer.openInRenderJob(start.openFile);
		renderer.setWarpStretcher(start.warpStretch);
		renderer.setChase(start.chase);
		renderer.m_multiProcessing = false;
		renderer.m_threads = 1;
		renderer.m_slots = std::make_unique<plugins::SlotInstances>(
			*start.hosts, [] {}, [](uint64_t) { return true; }, start.factory, start.remote);
		// Before they are made and activated; a real-time export keeps them real-time, also through external hardware.
		renderer.m_slots->setProcessMode(request.value("realTime", false) || hardware ? plugin::ProcessMode::Realtime
																					  : plugin::ProcessMode::Offline);
		renderer.setDevice(
			{{"blockSize", start.blockSize}, {"sampleRate", sampleRate}, {"captureSeconds", 0}, {"inputChannels", 0}});
		// While it plays through the hardware, the render clocks and timecodes the project's synchronization
		// destinations itself, as the hardware that follows the clock would otherwise not hear the render (#3334).
		if (hardware)
			renderer.syncSetup().applyForRender(settings.value("sync.setup"));
		// Wait on the plugin job queue, then publish their ready processors in this render's graph.
		start.hosts->run([] {}).get();
		job.checkCancelled();
		// The graph from before the plugins were ready never played: its delay lines have nothing to take over, and
		// growing one would crossfade into the render's first frames.
		renderer.rebuild(false);
		renderer.findMissingFiles();
		for (const ObjectId slot : start.activeSlots)
			require(needed.count(slot) == 0 || renderer.m_slots->status(slot) == "active" ||
					(!hardware && start.external.count(slot) != 0),
				"the plugin " + slotName(start.project, slot) + " couldn't be made for the render");
		if (start.live == nullptr)
			return renderer.mixdown(request, start.project, &job, batch);
		renderer.setMeterRms(
			static_cast<int>(settings.get(settings::g_meterRmsResolution)), settings.get(settings::g_meterRmsAes17));
		std::optional<ShownExport> shown;
		return renderer.mixdown(
			request, start.project, &job, batch, [&] { shown.emplace(*start.live, renderer, main, start.opened); });
	}

	Jobs::Work AudioEngine::mixdownWork(
		const Json& parameters, const Json& project, const Project* compiled, std::shared_ptr<MixdownFiles> batch)
	{
		const Json request = mixdownRequest(parameters, project);
		const RenderSnapshot& live = m_snapshots.latest();
		const auto played = [&]
		{
			if (compiled != nullptr || request.contains("renderEvents"))
				return requestedSnapshot(compiled != nullptr ? *compiled : m_project(), request, live.revision);
			const auto channels = request.at("channels").get<std::vector<ObjectId>>();
			if (const auto routed = throughInstruments(channels))
				return requestedSnapshot(*routed, request, live.revision);
			return requestedSnapshot(live, request);
		};
		const auto snapshot = std::make_shared<const RenderSnapshot>(played());
		requireHardware(*snapshot, project, request.at("channels").get<std::vector<ObjectId>>(),
			request.value("point", std::string("output")));
		const auto start = mixdownStart(*snapshot, request, project);
		return [start, request, snapshot, batch = std::move(batch)](JobContext& job)
		{ return renderMixdown(*start, request, *snapshot, batch.get(), job); };
	}

	std::vector<AudioEngine::MixdownRender> AudioEngine::mixdownRenders(
		const Json& settings, const Json& project, const Project* document) const
	{
		const RenderSnapshot& snapshot = m_snapshots.latest();
		const FileFormat format = formatFrom(settings, snapshot.sampleRate);
		Json request = settings;
		request["leadIn"] = true; // what sounds into the range; render in place and freeze leave it out
		if (!request.contains("channels"))
			for (const RenderBus& bus : snapshot.busses)
				if (bus.mainMix)
					request["channels"].push_back(bus.id);
		const auto channels = request.value("channels", std::vector<ObjectId>());
		require(!channels.empty(), "there is no main mix; give channels");
		require(std::set<ObjectId>(channels.begin(), channels.end()).size() == channels.size(),
			"channels names a channel twice");
		const std::string processing = settings.value("processing", std::string("insertsAndStrip"));
		if (processing == "dry")
			request["point"] = "source";
		for (const char* resolved :
			{"processing", "cycleMarkers", "arrangerChains", "markerChunk", "afterExport", "poolFolder"})
			request.erase(resolved);
		const bool complete = completePath(settings);
		std::vector<ExportRange> ranges = exportRanges(settings, project);
		if (ranges.front().kind == ExportRange::Kind::Positions)
		{
			ranges.front().start = settings.value("start", m_transport.settings().left);
			ranges.front().end = settings.value("end", m_transport.settings().right);
		}
		std::vector<std::string> stems =
			exportStems(format.naming, project, settings.at("name").get<std::string>(), channels, ranges);
		// The files of several renders don't replace each other: a name they share gets a number. With unique, each
		// file takes a free name as it is made.
		if (settings.value("conflicts", std::string("unique")) != "unique")
		{
			std::set<std::string> taken;
			for (std::string& stem : stems)
			{
				const std::string first = stem;
				for (int number = 2; !taken.insert(foldedName(fs::u8path(fileName(stem)))).second; ++number)
					stem = first + " (" + std::to_string(number) + ")";
			}
		}
		std::vector<MixdownRender> renders;
		auto stem = stems.cbegin();
		for (const ExportRange& range : ranges)
		{
			MixdownRender render{request, Json::object()};
			render.request["start"] = range.start;
			render.request["end"] = range.end;
			render.range["start"] = range.start;
			if (range.kind != ExportRange::Kind::Positions)
				render.range[range.kind == ExportRange::Kind::CycleMarker ? "cycleMarker" : "arrangerChain"] = range.id;
			if (settings.contains("markerChunk"))
				render.request["fileMarkers"] =
					markersOf(project, settings.at("markerChunk"), range, format.sampleRate / snapshot.sampleRate);
			if (range.kind == ExportRange::Kind::ArrangerChain)
			{
				render.chain = range.id;
				render.request["arrangerChain"] = true;
			}
			Json exports = Json::array();
			for (const ObjectId channel : channels)
			{
				exports.push_back({{"channel", channel}, {"stem", *stem++}});
				if (!complete)
					continue;
				// The output bus, with the channel alone playing into it: a render of its own for each channel.
				require(mixdownFormat(snapshot, channel, "output") != ChannelFormat::None, "channel has no audio");
				const ObjectId bus = signalPathBus(*document, channel);
				require(bus != 0, nameOf(project, channel).value_or("") + " plays into no output bus");
				MixdownRender alone = render;
				alone.alone = channel;
				alone.masterFx = processing == "completeSignalPathMasterFx";
				alone.request["channels"] = Json::array({bus});
				alone.request["exports"] = Json::array({exports.back()});
				renders.push_back(std::move(alone));
			}
			if (complete)
				continue;
			render.request["exports"] = std::move(exports);
			renders.push_back(std::move(render));
		}
		return renders;
	}

	std::vector<std::string> AudioEngine::takenFiles(const std::vector<MixdownRender>& renders) const
	{
		const RenderSnapshot& snapshot = m_snapshots.latest();
		std::vector<std::string> files;
		for (const MixdownRender& render : renders)
		{
			const FileFormat format = formatFrom(render.request, snapshot.sampleRate);
			const fs::path folder = fs::u8path(render.request.at("folder").get<std::string>());
			for (size_t i = 0; i < render.request.at("channels").size(); ++i)
			{
				const std::string stem = render.request.at("exports").at(i).at("stem").get<std::string>();
				std::vector<std::string> names;
				if (format.channelMode == "split")
					for (const Speaker speaker :
						speakers(mixdownFormat(snapshot, render.request.at("channels").at(i).get<ObjectId>(),
							render.request.value("point", std::string("output")))))
						names.push_back(stem + "-" + speakerName(speaker));
				else
					names.push_back(stem);
				for (const std::string& name : names)
				{
					const fs::path path = folder / fs::u8path(fileName(name) + extensionOf(format.format));
					std::error_code error;
					if (fs::exists(path, error))
						files.push_back(fs::absolute(path).u8string());
				}
			}
		}
		return files;
	}

	Jobs::Work AudioEngine::exportWork(const Json& settings, const Json& project,
		std::shared_ptr<const Project>& document, const std::shared_ptr<MixdownFiles>& batch)
	{
		copyFor(settings, m_project(), document);
		std::vector<MixdownRender> renders = mixdownRenders(settings, project, document.get());
		if (settings.value("conflicts", std::string("unique")) == "ask")
			if (const std::vector<std::string> taken = takenFiles(renders); !taken.empty())
				throw CommandError("the file " + taken.front() + " exists already" +
					(taken.size() > 1 ? ", and so do " + std::to_string(taken.size() - 1) + " others" : "") +
					"; export with the conflicts unique or overwrite");
		// Several renders publish their files together, once the last one is done.
		const std::shared_ptr<MixdownFiles> files =
			batch || renders.size() == 1 ? batch : std::make_shared<MixdownFiles>();
		// Here only what needs the command thread: the checks and the live engine's state. What each render plays is
		// made in the job when its turn comes, as many channels times many ranges would hold up every client and fill
		// the memory (#3007).
		const RenderSnapshot& live = m_snapshots.latest();
		for (MixdownRender& render : renders)
			render.request = mixdownRequest(render.request, project);
		// What plays into the MIDI devices of the external instruments on the way is in the files too: in the renders
		// of whole channels here, and in those of a complete signal path in the job.
		const HardwarePorts ports =
			hardwarePorts(m_settings.value("audio.externalInstruments"), m_settings.value("midi.devices"));
		std::shared_ptr<const Project> routed;
		std::shared_ptr<const RenderSnapshot> played; // by the renders without a complete signal path, of any range
		if (renders.front().alone == 0)
		{
			const Json& request = renders.front().request;
			const auto channels = request.at("channels").get<std::vector<ObjectId>>();
			routed = throughInstruments(channels);
			played = std::make_shared<const RenderSnapshot>(routed
					? requestedSnapshot(*routed, {{"channels", channels}}, live.revision)
					: renderSnapshot(live, channels));
			requireHardware(*played, project, channels, request.value("point", std::string("output")));
		}
		else if (!playsHardware() && !externalHardware(live).empty())
		{
			// ponytail: compiles each channel's signal path here, once whatever the ranges, but only for projects with
			// external hardware that can't play now; a walk of the routing alone could tell which of them the paths
			// have.
			std::set<ObjectId> checked;
			for (const MixdownRender& render : renders)
				if (checked.insert(render.alone).second)
					requireHardware(requestedSnapshot(completeSignalPath(*document, render.alone, render.masterFx),
										render.request, live.revision),
						project, render.request.at("channels").get<std::vector<ObjectId>>(), "output");
		}
		const auto start = mixdownStart(played ? *played : live, renders.front().request, project);
		return [renders = std::move(renders), document = routed ? routed : document, played, ports, start,
				   revision = live.revision, files, own = files != batch](JobContext& job)
		{
			try
			{
				Json result = {{"files", Json::array()}};
				for (size_t i = 0; i < renders.size(); ++i)
				{
					SerialProgress progress(job, i, renders.size(),
						renders.size() == 1
							? ""
							: "Render " + std::to_string(i + 1) + "/" + std::to_string(renders.size()) + ": ");
					progress.checkCancelled();
					const MixdownRender& render = renders[i];
					Json request = render.request;
					const auto snapshot = [&]
					{
						if (render.chain == 0 && render.alone == 0)
							return *played;
						Project project = *document;
						if (render.chain != 0)
						{
							project.arrangerMode = true;
							project.arrangerChain = render.chain;
							project.arrangerJump = ArrangerJump::None;
						}
						if (render.alone != 0)
						{
							playThroughInstruments(project, {render.alone}, ports);
							request.update(leftOutTracks(project, render.alone));
							project = completeSignalPath(std::move(project), render.alone, render.masterFx);
						}
						return requestedSnapshot(std::move(project), request, revision);
					};
					const Json rendered = renderMixdown(*start, request, snapshot(), files.get(), progress);
					for (Json file : rendered.at("files"))
					{
						file.update(render.range);
						result["files"].push_back(std::move(file));
					}
				}
				if (own)
					files->publish(job);
				return result;
			}
			catch (...)
			{
				if (own)
					files->discard(); // before job.finished, even while this closure still owns them
				throw;
			}
		};
	}

	std::function<void(JobContext& job, Json& result)> AudioEngine::afterExport(
		const Json& settings, const Json& project, CommandContext& context)
	{
		const std::string action = settings.value("afterExport", std::string("nothing"));
		if (action == "nothing")
			return [](JobContext&, Json&) {};
		Json finish = {{"afterExport", action}, {"sampleRate", project.at("sampleRate")},
			{"opened", context.call("project.revision").at("project")}};
		if (action == "createNewProject")
		{
			// The new project would refer to files of this one's (p. 1485).
			const Json media = context.call("project.location").at("mediaFolder");
			std::error_code error;
			require(!media.is_string() ||
					fs::weakly_canonical(fs::u8path(settings.at("folder").get<std::string>()), error) !=
						fs::weakly_canonical(fs::u8path(media.get<std::string>()), error),
				"a new project isn't made of files in this project's audio folder; choose another folder");
			finish["project"] = mixdownProject(project);
			finish["name"] = settings.at("name");
		}
		else if (settings.contains("poolFolder"))
		{
			const Json& folder = settings.at("poolFolder");
			const Json& folders = project.at("poolFolders");
			require(std::any_of(folders.begin(), folders.end(),
						[&folder](const Json& candidate) { return candidate.at("id") == folder; }),
				"no pool folder " + folder.dump());
			finish["poolFolder"] = folder;
		}
		return [finish = std::move(finish)](JobContext& job, Json& result)
		{
			Json parameters = finish;
			parameters["files"] = result.at("files");
			try
			{
				result.update(job.command("mixdown.finishExport", std::move(parameters)));
			}
			catch (const CommandError& error)
			{
				throw CommandError(std::string("the files are exported, but not inserted: ") + error.what());
			}
		};
	}

	Json mixdownParameters()
	{
		return Json::parse(R"({"type": "object", "additionalProperties": false, "required": ["folder", "name"],
					"properties": {"folder": {"type": "string"}, "name": {"type": "string", "minLength": 1},
					"channels": {"type": "array", "items": {"type": "integer"}},
					"start": {"type": "integer", "minimum": 0}, "end": {"type": "integer", "minimum": 0},
					"cycleMarkers": {"type": "array", "minItems": 1, "items": {"type": "integer"}},
					"arrangerChains": {"type": "array", "minItems": 1, "items": {"type": "integer"}},
					"processing": {"type": "string", "enum": ["insertsAndStrip", "dry", "completeSignalPath",
						"completeSignalPathMasterFx"]},
					"format": {"type": "string", "enum": ["wav", "aiff", "flac", "mp3", "ogg"]},
					"channelMode": {"type": "string", "enum": ["interleaved", "split", "mono", "leftRight"]},
					"waveExtensible": {"type": "boolean"}, "rf64": {"type": "boolean"},
					"flacCompression": {"type": "integer", "minimum": 0, "maximum": 8},
					"mp3BitRate": {"type": "integer", "enum": [8, 16, 24, 32, 40, 48, 56, 64, 80, 96, 112, 128, 144,
						160, 192, 224, 256, 320]},
					"mp3HighQuality": {"type": "boolean"},
					"oggQuality": {"type": "integer", "minimum": -1, "maximum": 10},
					"tags": {"type": "object", "additionalProperties": false, "properties": {
						"title": {"type": "string", "maxLength": 1000}, "artist": {"type": "string", "maxLength": 1000},
						"album": {"type": "string", "maxLength": 1000}, "year": {"type": "string", "maxLength": 1000},
						"genre": {"type": "string", "maxLength": 1000}, "track": {"type": "string", "maxLength": 1000},
						"comment": {"type": "string", "maxLength": 1000}}},
					"sampleFormat": {"type": "string", "enum": ["int16", "int24", "int32", "float32", "float64"]},
					"sampleRate": {"type": "number"}, "dither": {"type": "boolean"}, "normalize": {"type": "number"},
					"conflicts": {"type": "string", "enum": ["unique", "overwrite", "ask"]},
					"realTime": {"type": "boolean"}, "updateDisplay": {"type": "boolean"},
					"afterExport": {"type": "string", "enum": ["nothing", "insertToPool", "createAudioTrack",
						"createNewProject"]},
					"poolFolder": {"type": "integer", "minimum": 1},
					"markerChunk": {"type": "array", "minItems": 1, "items": {"type": "integer"}},
					"ixml": {"type": "object", "additionalProperties": false, "properties": {
						"tempo": {"type": "boolean"}, "dualMono": {"type": "boolean"}}},
					"namingScheme": {"type": "object", "additionalProperties": false, "required": ["attributes"],
						"properties": {"attributes": {"type": "array", "minItems": 1, "maxItems": 16,
							"items": {"type": "object", "additionalProperties": false, "required": ["type"],
								"properties": {"type": {"type": "string", "enum": ["name", "freeText",
									"channelNumber", "channelType", "channelName", "projectName", "counter",
									"cycleMarkerName", "cycleMarkerId"]},
								"text": {"type": "string"}}}},
							"separator": {"type": "string", "maxLength": 16},
							"counterStart": {"type": "integer", "minimum": 0, "maximum": 999999},
							"digits": {"type": "integer", "minimum": 1, "maximum": 9}}},
					"broadcastWave": {"type": "object", "additionalProperties": false, "properties": {
						"description": {"type": "string"}, "author": {"type": "string"},
						"reference": {"type": "string"}}},
											"point": {"type": "string", "enum": ["output", "panner", "fader", "strip", "inserts",
												"source"]},
											"tail": {"type": "number", "minimum": 0, "maximum": 60}}})");
	}

	std::set<ObjectId> upstreamObjects(const RenderSnapshot& snapshot, const std::vector<ObjectId>& targets)
	{
		std::set<ObjectId> quiet;
		for (const RenderChannel& channel : snapshot.channels)
			if (channel.quiet && std::find(targets.begin(), targets.end(), channel.id) == targets.end())
				quiet.insert(channel.id);
		const graph::GraphDesc graph = graph::describe(snapshot);
		std::vector<std::vector<std::pair<int, bool>>> inputs(graph.nodes.size()); // node, through events
		for (const auto* edges : {&graph.audio, &graph.events})
			for (const auto& edge : *edges)
				inputs.at(static_cast<size_t>(edge.to)).emplace_back(edge.from, edges == &graph.events);
		std::vector<bool> needed(graph.nodes.size(), false);
		std::vector<std::pair<size_t, bool>> pending;
		for (size_t i = 0; i < snapshot.busses.size() + snapshot.channels.size(); ++i)
			if (std::find(targets.begin(), targets.end(), graph.nodes[i].object) != targets.end())
				pending.emplace_back(i, false);
		// A kept channel's split slots need their two destinations, also quiet ones: without them the slot would
		// count as not split and play into its own channel.
		std::map<ObjectId, std::vector<size_t>> splits;
		for (const RenderChannel& channel : snapshot.channels)
			for (const RenderSlot& slot : channel.slots)
				if (splitOutput(slot))
					for (const int destination : {slot.splitLeft, slot.splitRight})
						splits[channel.id].push_back(snapshot.busses.size() + static_cast<size_t>(destination));
		std::set<ObjectId> objects;
		while (!pending.empty())
		{
			const auto [node, events] = pending.back();
			pending.pop_back();
			if (needed[node] || (!events && quiet.count(graph.nodes[node].object) != 0))
				continue;
			needed[node] = true;
			objects.insert(graph.nodes[node].object);
			if (const auto split = splits.find(graph.nodes[node].object); split != splits.end())
				for (const size_t destination : split->second)
					pending.emplace_back(destination, true);
			for (const auto& [input, through] : inputs[node])
				pending.emplace_back(static_cast<size_t>(input), through);
		}
		return objects;
	}

	RenderFolder::RenderFolder(const std::string& kind)
		: m_path(fs::temp_directory_path() / "gnubase" / (kind + "-" + std::to_string(std::random_device{}())))
	{
	}

	RenderFolder::~RenderFolder()
	{
		std::error_code ignored;
		fs::remove_all(m_path, ignored);
	}

	std::string objectName(const Json& project, ObjectId object)
	{
		return nameOf(project, object).value_or("");
	}

	// A slot's plugin and its channel in project.get's project, for errors: e.g. "Gain and pan on Guitar". An
	// instrument slot's id is its channel's (#73), so it isn't among the slots: name the instrument and its track.
	std::string slotName(const Json& project, ObjectId slot)
	{
		for (const Json& found : project.at("slots"))
			if (found.at("id") == slot)
			{
				const std::string name = found.value("name", std::string());
				return (name.empty() ? found.at("plugin").get<std::string>() : name) + " on " +
					nameOf(project, found.at("channel").get<ObjectId>()).value_or("its channel");
			}
		for (const Json& channel : project.at("channels"))
			if (channel.at("id") == slot)
			{
				const std::string instrument = channel.value("instrument", std::string());
				if (!instrument.empty())
					return instrument + " on " + nameOf(project, slot).value_or("its track");
			}
		return "plugin slot " + std::to_string(slot);
	}

	void checkFileChannels(const Json& settings, int channels, const std::string& source)
	{
		const std::string format = settings.value("format", std::string("wav"));
		if (settings.value("channelMode", std::string("interleaved")) != "interleaved")
			return;
		const auto check = [channels, &source](int most, const std::string& count, const std::string& file)
		{
			require(channels <= most,
				source + " has more than " + count + " channels; " + file + " file has at most " + count +
					" channels, so choose another channelMode");
		};
		if (format == "mp3")
			check(2, "two", "an MP3");
		else if (format == "flac")
			check(8, "8", "a FLAC");
		else if (format == "ogg")
			check(8, "8", "an Ogg Vorbis");
	}

	void checkMixdownFormat(const Json& parameters, double projectRate)
	{
		(void)formatFrom(parameters, projectRate);
	}

	void AudioEngine::registerMixdownCommands(Engine& engine)
	{
		registerFormatPresets(engine);
		registerNamingSchemePresets(engine);
		registerQueueCommands(engine);
		engine.registerCommand(
			{"mixdown.export", 2,
				"Exports an audio mixdown (reference manual pp. 1479-1502): renders the range from start to end, in "
				"project samples (default: the left to the right locator), offline as transport.locate, "
				"transport.play and audio.render would, without cycle, pre-roll, click and arranger mode (the timeline "
				"plays, not the chain, unless arrangerChains names some), and writes what each of "
				"channels (output busses and audio, instrument, rack instrument, group, folder group and effect "
				"channels, after their fader and panner; default: the main mix) puts out into a file of its own in "
				"folder, which is created if "
				"needed. The file is called name, or name - <channel name> for several channels, with the format's "
				"extension. WAV-only waveExtensible (default true) allows extensible headers for multichannel files; "
				"false uses a plain PCM/float header. WAV-only rf64 (default true) allows files larger than 4 GB; "
				"false fails and cleans up an export that would exceed that limit. FLAC-only flacCompression is "
				"0 to 8 (default 5), trading encoding work for compression without changing samples. "
				"format: wav (the default), aiff, flac, mp3 or ogg (Ogg Vorbis). sampleFormat: int16, int24 (the "
				"default), int32, float32 or float64; AIFF takes the integer ones, FLAC int16 and int24, and the "
				"lossy mp3 and ogg ignore it and dither. MP3-only mp3BitRate is the constant bit rate in kbit/s "
				"(default 128): 32 to 320 at 32000, 44100 and 48000 Hz, 8 to 160 at 16000, 22050 and 24000 Hz and 8 "
				"to 64 at 8000, 11025 and 12000 Hz, the sample rates MP3 has; others are refused, and so are sources "
				"with more than two channels, or 8 for flac and ogg, unless channelMode reduces them. The lowest bit "
				"rates, such as 32 to 56 "
				"for stereo at 44100 and 48000 Hz, have no room for the encoder's delay, so those files start some 25 "
				"ms late and are longer than the export. MP3-only mp3HighQuality (default "
				"false) encodes slower and better at the project's sample rate, or at 44100 or 48000 Hz if MP3 "
				"doesn't have it, ignoring sampleRate. Ogg-only oggQuality is -1 (smallest) to 10 (best), default 3, "
				"with a variable bit rate, at up to 200000 Hz; surround channels are in Vorbis's speaker order. tags "
				"are the title, artist, album, year, genre, track and comment of MP3 (ID3) and Ogg Vorbis files; "
				"empty ones are left out. "
				"channelMode: interleaved (the default) keeps all speakers in one file; split writes a mono file per "
				"speaker, suffixed -L, -R, -LFE and so on, and each file result includes its speaker. mono sums stereo "
				"at the project's pan law center gain, averages all surround speakers including LFE, takes "
				"the first component of Ambisonics alone, and leaves mono unchanged. leftRight extracts only L and R "
				"into a stereo file, refusing sources without those "
				"speakers. "
				"Modes use the selected point's format, after its panner when applicable, before rate conversion, "
				"normalization and dither; split files are normalized individually. sampleRate: the file's, converted "
				"from the project's (the default). dither: TPDF dither for int16 and int24. normalize: the "
				"file's peak in dBFS (-60 to 0). conflicts: unique (the default) adds a number to a name that is "
				"taken, overwrite replaces the file, ask refuses the export if a file exists (see mixdown.conflicts). "
				"cycleMarkers (ids of cycle markers) or arrangerChains (ids of arranger chains) export the ranges of "
				"these instead of start to end, each channel into a file per range (reference manual pp. 1480-1481); "
				"with several ranges the names end in the marker's or chain's name, and each file result has its "
				"cycleMarker or arrangerChain. A chain plays its steps with their repeats in their order, without "
				"their repeat modes. processing (reference manual p. 1484): insertsAndStrip (the default) is what "
				"each channel puts out; dry is source of point, before the plugin slots, EQ and panner, for channels "
				"only; completeSignalPath is what the channel plays alone into its output bus, through its groups and "
				"effect channels, before the bus's own settings, and completeSignalPathMasterFx after them. "
				"Whatever the range and processing, the files follow the open editors' soloEditor and soloInstrument "
				"(editor.set) as they are when the export starts. "
				"broadcastWave gives WAV files a Broadcast Wave chunk: its description, author and reference default "
				"to the preferences audio.broadcastDescription, "
				"audio.broadcastAuthor and audio.broadcastReference and are cut to 256, 32 and 32 bytes; it has the "
				"date and time of the export and as its time reference where the file starts plus the project's start "
				"time. markerChunk (ids of marker tracks) gives WAV files cue points at these tracks' markers, with "
				"their names, or their numbers without one, and the lengths of cycle markers, as far as the file plays "
				"them (p. 1483). ixml gives WAV and AIFF files an iXML chunk with the project's name and frame rate, "
				"audio.broadcastAuthor, the time reference and the channels; its tempo adds the tempo and signature "
				"where the file starts, and dualMono calls a stereo file's channels L-MIX and R-MIX instead of LEFT "
				"and RIGHT. point renders channels from inside their strip instead of after "
				"the fader and panner (output, the default), in the channel's format, as render in place and freeze "
				"do: source is what plays on the channel, before its pre section and plugin slots; inserts is after "
				"the slots, before the strip's other sections unless those are before the slots; strip is after those, "
				"before the fader; fader is after "
				"the fader and the mute, before the panner; panner is after "
				"the panner, in the format it makes, without the fader and the mute. Each file skips the latency of "
				"its path (the plugin slots, strip look-ahead and longest path into its node, or with point the "
				"latency up to that point), so it starts at start and lines up with the project timeline. tail "
				"renders up to that many seconds (0 to 60) after end, ending after the last sample a 24-bit file "
				"doesn't hold as silence. What still sounds at start from before it, such as reverb, echoes and "
				"releases, is in the files (reference manual p. 1490): the render plays from the project's start and "
				"leaves out what comes before start, so a late range takes about as long as the project up to its end; "
				"mute an event to keep its tail out. An arranger chain plays from its first step. namingScheme names "
				"the "
				"files by attributes instead (see mixdown.namingPreview); name stays the one the name attribute adds. "
				"realTime (default false) renders as slowly as playback would take, from up to 30 s before start, "
				"with the plugins in real-time mode instead of offline mode, for plugins that need time to settle "
				"(reference manual p. 1485). An export through external effects or instruments (externalEffect.add, "
				"externalInstrument.add) always renders in real time, through the audio device, and what they return "
				"is in "
				"the files: the device must run, the project's external hardware is silent meanwhile, and the job "
				"fails if "
				"the device stops or drops out or the computer can't keep up. The files lack the notes of MIDI tracks "
				"that play into an external instrument's MIDI device themselves instead of into its track. "
				"updateDisplay (p. 1486) shows the "
				"levels of the export on the meters while it renders, and their maxima until meter.reset (see "
				"meter.get); realTime always does. afterExport (p. 1485) takes the files once they are written: "
				"insertToPool adds clips of them to the pool, in poolFolder (a pool folder's id) if given; "
				"createAudioTrack also places them where they start, on a new audio track per exported channel, in "
				"its files' format; both are one undo step, and the job fails, keeping the files, if another project "
				"was opened meanwhile. "
				"createNewProject, for WAV and AIFF files outside the project's audio folder, instead writes a project "
				"file next to them, called name, with these tracks and this project's tempo and signatures; the open "
				"project stays, and project.load opens the new one. The transport and its "
				"settings are as before afterwards; a device "
				"continues running, and separate plugin instances render in offline mode (or in real-time mode with "
				"realTime). Refused while the device runs at "
				"another sample rate than the project. Returns the files written, each with its channel, name, "
				"absolute path, frames, format (its channel format, such as 7.1.4 or 1OA) and start (in project "
				"samples) in the job result, and with afterExport the ids of the media, clips, tracks and events it "
				"made or project, the new project's path. Returns a cancellable job immediately; progress and "
				"completion are job.progress and job.finished events. Rendering uses a private starting snapshot and "
				"leaves "
				"playback running. The job fails, naming the plugin and its channel, when a plugin that plays live "
				"can't be "
				"made for the render or fails during it, and naming the file when an audio file that it plays can't be "
				"opened or read, or isn't within 30 s. Files that were missing before play as silence, and the job "
				"result names them in missingFiles.",
				mixdownParameters(),
				{{"type", "object"}, {"properties", {{"job", Jobs::schema()}}}, {"required", {"job"}}}, false},
			[this, &engine](CommandContext& context)
			{
				const Json project = context.call("project.get");
				std::shared_ptr<const Project> document;
				return engine.startJob("mixdown.export",
					[work = exportWork(context.parameters(), project, document),
						after = afterExport(context.parameters(), project, context)](JobContext& job)
					{
						Json result = work(job);
						after(job, result);
						return result;
					});
			});
		engine.registerCommand(
			{"mixdown.conflicts", 1,
				"The files that exist already where an export would write its files (reference manual p. 1482, Always "
				"Ask), as absolute paths: of settings, mixdown.export's parameters, whatever their conflicts say, or "
				"without settings, of the saved export queue's entries whose conflicts are ask. These are the files "
				"that overwrite would replace, each once. Ask the user what to "
				"do with them, then export with the conflicts unique or overwrite. Changes nothing.",
				{{"type", "object"}, {"additionalProperties", false},
					{"properties", {{"settings", mixdownParameters()}}}},
				Json::parse(R"({"type": "object", "required": ["files"], "properties": {"files": {"type": "array",
					"items": {"type": "string"}}}})"),
				true},
			[this](CommandContext& context)
			{
				const Json project = context.call("project.get");
				std::vector<Json> exports;
				if (context.parameters().contains("settings"))
				{
					exports.push_back(context.parameters().at("settings"));
				}
				else
				{
					const Json queue = context.call("mixdown.queueGet");
					for (const Json& entry : queue.at("entries"))
						if (entry.at("settings").at("conflicts") == "ask")
							exports.push_back(entry.at("settings"));
				}
				Json files = Json::array();
				std::shared_ptr<const Project> document;
				for (Json& settings : exports)
				{
					settings["conflicts"] = "overwrite"; // the names that overwriting would write
					copyFor(settings, m_project(), document);
					for (std::string& file : takenFiles(mixdownRenders(settings, project, document.get())))
						if (std::find(files.begin(), files.end(), file) == files.end()) // several jobs' file
							files.push_back(std::move(file));
				}
				return Json{{"files", std::move(files)}};
			});
		engine.registerCommand(
			{"mixdown.namingPreview", 1,
				"Previews the file names a naming scheme (reference manual pp. 1486-1488) gives mixdown.export's "
				"channels: for each, the name without its extension, as the file will be called (characters that file "
				"systems refuse replaced by _; a name that is taken still gets a number). Takes mixdown.export's name "
				"and namingScheme. namingScheme joins its attributes with the separator (default \" - \"), skipping "
				"empty ones: name, freeText (with its text), channelNumber (the position of the bus among the "
				"busses or of the track among those with a channel, from 1), channelType (the track's type, or bus), "
				"channelName, projectName, cycleMarkerName and cycleMarkerId (its number) of the exported cycle "
				"marker, and counter, which counts the channels from counterStart (default 1), running on through the "
				"ranges, padded with zeros to digits (default 1). With cycleMarkers or arrangerChains, as in "
				"mixdown.export, the names are of every channel in the first range, then in the next. With channelMode "
				"split, mixdown.export gives all "
				"files of a channel its name and counter and adds the speaker's suffix (-L). Changes nothing.",
				[]
				{
					Json schema = Json::parse(R"({"type": "object", "additionalProperties": false,
						"required": ["name", "channels", "namingScheme"],
						"properties": {"name": {"type": "string", "minLength": 1},
						"channels": {"type": "array", "items": {"type": "integer"}}}})");
					const Json exportProperties = mixdownParameters().at("properties");
					for (const char* key : {"cycleMarkers", "arrangerChains", "namingScheme"})
						schema["properties"][key] = exportProperties.at(key);
					return schema;
				}(),
				Json::parse(R"({"type": "object", "required": ["names"], "properties": {"names": {"type": "array",
					"items": {"type": "object", "required": ["channel", "name"],
					"properties": {"channel": {"type": "integer"}, "name": {"type": "string"}}}}}})"),
				false},
			[](CommandContext& context)
			{
				const Json& parameters = context.parameters();
				const FileFormat format = formatFrom(parameters, 48000.0);
				const Json project = context.call("project.get");
				const auto channels = parameters.at("channels").get<std::vector<ObjectId>>();
				const std::vector<std::string> stems = exportStems(format.naming, project,
					parameters.at("name").get<std::string>(), channels, exportRanges(parameters, project));
				Json names = Json::array();
				for (size_t i = 0; i < stems.size(); ++i)
					names.push_back({{"channel", channels[i % channels.size()]}, {"name", fileName(stems[i])}});
				return Json{{"names", std::move(names)}};
			});
		engine.registerCommand(
			{"mixdown.quickExport", 2,
				"Quick audio export (reference manual pp. 1478-1479): writes the main mix of the whole project, from "
				"the start of the first event to the end of the last, with the tail of the effects after it (up to 30 "
				"s, to the last sample a 24-bit file doesn't hold as silence), to the WAV file at path with 24-bit "
				"samples at the project's sample rate, as mixdown.export does, including skipping the main mix's "
				"path latency, with a private render that leaves the live graph, plugins and transport as they are. "
				"In arranger mode with a chain that has steps it writes the active chain once instead, from its first "
				"step to its last with their repeats but not their repeat modes, without a tail. "
				"Refused for a project without events, while recording, "
				"without an audio device, and while the device runs at another sample rate than the project. An "
				"existing file is replaced. Returns a cancellable job immediately; progress and completion are "
				"job.progress and job.finished events, and the job's result is the file's absolute path and frames. "
				"The job fails if a plugin that plays or is still loading live can't be made for the render or fails "
				"during it.",
				Json::parse(R"({"type": "object", "additionalProperties": false, "required": ["path"],
					"properties": {"path": {"type": "string", "minLength": 1}}})"),
				{{"type", "object"}, {"properties", {{"job", Jobs::schema()}}}, {"required", {"job"}}}, false},
			[this, &engine](CommandContext& context)
			{
				const RenderSnapshot& snapshot = m_snapshots.latest();
				std::optional<time::Samples> first;
				for (const RenderChannel& channel : snapshot.channels)
				{
					for (const RenderAudioEvent& event : channel.audioEvents)
						first = std::min(first.value_or(event.start), event.start);
					for (const RenderNote& note : channel.notes)
						first = std::min(first.value_or(note.start), note.start);
					if (channel.layerFeed)
						for (const RenderNote& note : channel.layerFeed->notes)
							first = std::min(first.value_or(note.start), note.start);
				}
				if (first)
					first = std::max<time::Samples>(*first, 0); // a track delay moves audio before the project start
				time::Samples end = projectEnd();
				if (!first || end <= *first)
					throw CommandError("the project has no events to export");
				// An active arranger chain is the range, without a tail (reference manual p. 1478).
				const ArrangerPlan& chain = *snapshot.arranger;
				if (chain.plays())
				{
					const auto section = [&chain](const ArrangerPlanStep& step) -> const ArrangerSection&
					{ return chain.sections.at(static_cast<size_t>(step.section)); };
					first = section(chain.steps.front()).start;
					end = *first;
					for (const ArrangerPlanStep& step : chain.steps)
						end += (section(step).end - section(step).start) * step.repeats;
				}
				// mixdown.export's private render as a job, so that the command thread doesn't wait for the plugin
				// hosts while its plugins are made and destroyed (#718).
				const fs::path path = fs::u8path(context.parameters().at("path").get<std::string>());
				const Json request = {{"path", path.u8string()}, {"folder", path.parent_path().u8string()},
					{"start", *first}, {"end", end}, {"tail", chain.plays() ? 0.0 : g_maxTailSeconds},
					{"arrangerChain", chain.plays()}, {"conflicts", "overwrite"}};
				return engine.startJob("mixdown.quickExport",
					[work = mixdownWork(request, context.call("project.get"))](JobContext& job)
					{
						const Json file = work(job).at("files").at(0);
						return Json{{"path", file.at("path")}, {"frames", file.at("frames")}};
					});
			});
	}
}
