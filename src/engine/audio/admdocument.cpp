// SPDX-License-Identifier: GPL-3.0-or-later
#include "engine/audio/admdocument.h"

#include <pugixml.hpp>

#include <array>
#include <cmath>
#include <cstdint>
#include <iomanip>
#include <locale>
#include <optional>
#include <sstream>

namespace gnubase::engine::adm
{
	namespace
	{
		constexpr uint32_t g_firstId = 0x1001; // the lower ones are the common definitions' of BS.2094
		constexpr int g_speakers = 1;          // the type DirectSpeakers
		constexpr int g_objects = 3;           // the type Objects

		std::string hex(uint32_t value, int digits)
		{
			std::ostringstream text;
			text.imbue(std::locale::classic());
			text << std::hex << std::setw(digits) << std::setfill('0') << value;
			return text.str();
		}

		// An id such as AC_00031001.
		std::string idOf(const char* prefix, int type, uint32_t number)
		{
			return std::string(prefix) + "_" + hex(static_cast<uint32_t>(type), 4) + hex(number, 4);
		}

		std::string fixed(double value, int decimals)
		{
			std::ostringstream text;
			text.imbue(std::locale::classic());
			text << std::fixed << std::setprecision(decimals) << value;
			return text.str();
		}

		std::string timeText(time::Samples frames, double sampleRate)
		{
			// In whole units of 10 microseconds, which a player can tell from the frames, so that blocks meet.
			const auto units =
				static_cast<int64_t>(std::floor((static_cast<double>(frames) / sampleRate * 1e5) + 1e-6));
			std::ostringstream text;
			text.imbue(std::locale::classic());
			text << std::setfill('0') << std::setw(2) << units / 360000000 << ':' << std::setw(2)
				 << units / 6000000 % 60 << ':' << std::setw(2) << units / 100000 % 60 << '.' << std::setw(5)
				 << units % 100000;
			return text.str();
		}

		void add(pugi::xml_node parent, const char* name, const std::string& value)
		{
			parent.append_child(name).text().set(value.c_str());
		}

		void addCoordinate(pugi::xml_node block, const char* coordinate, double value, int decimals)
		{
			pugi::xml_node position = block.append_child("position");
			position.append_attribute("coordinate") = coordinate;
			position.text().set(fixed(value == 0.0 ? 0.0 : value, decimals).c_str());
		}

		struct SpeakerInfo
		{
			const char* label;
			double azimuth; // degrees, to the left
			double elevation;
		};

		// The labels and nominal directions of BS.2051. With side speakers the surround ones are further behind.
		SpeakerInfo speakerInfo(Speaker speaker, bool sides)
		{
			switch (speaker)
			{
			case Speaker::L:
				return {"M+030", 30.0, 0.0};
			case Speaker::R:
				return {"M-030", -30.0, 0.0};
			case Speaker::Lfe:
				return {"LFE1", 0.0, -30.0};
			case Speaker::Ls:
				return sides ? SpeakerInfo{"M+135", 135.0, 0.0} : SpeakerInfo{"M+110", 110.0, 0.0};
			case Speaker::Rs:
				return sides ? SpeakerInfo{"M-135", -135.0, 0.0} : SpeakerInfo{"M-110", -110.0, 0.0};
			case Speaker::Cs:
				return {"M+180", 180.0, 0.0};
			case Speaker::Sl:
				return {"M+090", 90.0, 0.0};
			case Speaker::Sr:
				return {"M-090", -90.0, 0.0};
			case Speaker::Tfl:
				return {"U+045", 45.0, 30.0};
			case Speaker::Tfr:
				return {"U-045", -45.0, 30.0};
			case Speaker::Tbl:
				return {"U+135", 135.0, 30.0};
			case Speaker::Tbr:
				return {"U-135", -135.0, 30.0};
			case Speaker::Tsl:
				return {"U+090", 90.0, 30.0};
			case Speaker::Tsr:
				return {"U-090", -90.0, 30.0};
			default:
				return {"M+000", 0.0, 0.0};
			}
		}

		// One of the file's channels: its number among those of its type, and its pack's.
		struct Track
		{
			int type = 0;
			uint32_t channel = 0;
			uint32_t pack = 0;
		};

		std::vector<Track> tracksOf(const Scene& scene)
		{
			std::vector<Track> tracks;
			tracks.reserve(static_cast<size_t>(channelCount(scene.bed.format)) + scene.objects.size());
			for (int c = 0; c < channelCount(scene.bed.format); ++c)
				tracks.push_back({g_speakers, g_firstId + static_cast<uint32_t>(c), g_firstId});
			for (size_t i = 0; i < scene.objects.size(); ++i)
				tracks.push_back(
					{g_objects, g_firstId + static_cast<uint32_t>(i), g_firstId + static_cast<uint32_t>(i)});
			return tracks;
		}

		std::string trackUid(size_t track)
		{
			return "ATU_" + hex(static_cast<uint32_t>(track + 1), 8);
		}
	}

	void simplify(std::vector<Block>& blocks)
	{
		std::vector<Block> joined;
		for (const Block& block : blocks)
		{
			const auto same = [&block](const Block& other)
			{
				return block.position.x == other.position.x && block.position.y == other.position.y &&
					block.position.z == other.position.z;
			};
			// A block that moved ends at its position, so only the one after it can go on standing there.
			const size_t count = joined.size();
			const bool stands = count == 1 || (count > 1 && same(joined[count - 2]));
			if (count > 0 && stands && same(joined.back()))
				joined.back().length += block.length;
			else
				joined.push_back(block);
		}
		blocks = std::move(joined);
	}

	std::string axml(const Scene& scene)
	{
		pugi::xml_document document;
		pugi::xml_node declaration = document.append_child(pugi::node_declaration);
		declaration.append_attribute("version") = "1.0";
		declaration.append_attribute("encoding") = "UTF-8";
		pugi::xml_node root = document.append_child("ebuCoreMain");
		root.append_attribute("xmlns") = "urn:ebu:metadata-schema:ebucore";
		pugi::xml_node formatElement = root.append_child("coreMetadata").append_child("format");
		pugi::xml_node format = formatElement.append_child("audioFormatExtended");
		format.append_attribute("version") = "ITU-R_BS.2076-2";

		const auto named = [&format](const char* element, const char* id, const std::string& value, const char* name,
							   const std::string& text)
		{
			pugi::xml_node node = format.append_child(element);
			node.append_attribute(id) = value.c_str();
			node.append_attribute(name) = text.c_str();
			return node;
		};
		const auto objectId = [](int input) { return "AO_" + hex(g_firstId + static_cast<uint32_t>(input - 1), 4); };
		const std::string end = timeText(scene.frames, scene.sampleRate);
		const int bedChannels = channelCount(scene.bed.format);
		const size_t beds = bedChannels > 0 ? 1 : 0;

		pugi::xml_node programme =
			named("audioProgramme", "audioProgrammeID", "APR_1001", "audioProgrammeName", scene.programme);
		programme.append_attribute("start") = timeText(0, scene.sampleRate).c_str();
		programme.append_attribute("end") = end.c_str();
		add(programme, "audioContentIDRef", "ACO_1001");
		const pugi::xml_node content =
			named("audioContent", "audioContentID", "ACO_1001", "audioContentName", scene.programme);
		if (beds > 0)
			add(content, "audioObjectIDRef", objectId(scene.bed.objectId));
		for (const Object& object : scene.objects)
			add(content, "audioObjectIDRef", objectId(object.objectId));

		const auto addObject = [&](int id, const std::string& name, const Track& first, size_t track, int count)
		{
			pugi::xml_node node = named("audioObject", "audioObjectID", objectId(id), "audioObjectName", name);
			node.append_attribute("start") = timeText(0, scene.sampleRate).c_str();
			node.append_attribute("duration") = end.c_str();
			add(node, "audioPackFormatIDRef", idOf("AP", first.type, first.pack));
			for (int c = 0; c < count; ++c)
				add(node, "audioTrackUIDRef", trackUid(track + static_cast<size_t>(c)));
		};
		const std::vector<Track> tracks = tracksOf(scene);
		if (beds > 0)
			addObject(scene.bed.objectId, scene.bed.name, tracks.front(), 0, bedChannels);
		for (size_t i = 0; i < scene.objects.size(); ++i)
		{
			const size_t track = static_cast<size_t>(bedChannels) + i;
			addObject(scene.objects[i].objectId, scene.objects[i].name, tracks[track], track, 1);
		}

		const auto typed = [](pugi::xml_node node, int type)
		{
			node.append_attribute("typeLabel") = hex(static_cast<uint32_t>(type), 4).c_str();
			node.append_attribute("typeDefinition") = type == g_speakers ? "DirectSpeakers" : "Objects";
		};
		const auto addPack = [&](const std::string& name, const Track& first, int count)
		{
			const pugi::xml_node pack = named("audioPackFormat", "audioPackFormatID",
				idOf("AP", first.type, first.pack), "audioPackFormatName", name);
			typed(pack, first.type);
			for (int c = 0; c < count; ++c)
				add(pack, "audioChannelFormatIDRef", idOf("AC", first.type, first.channel + static_cast<uint32_t>(c)));
		};
		if (beds > 0)
			addPack(scene.bed.name, tracks.front(), bedChannels);
		for (size_t i = 0; i < scene.objects.size(); ++i)
			addPack(scene.objects[i].name, tracks[static_cast<size_t>(bedChannels) + i], 1);

		const std::vector<Speaker>& layout = speakers(scene.bed.format);
		const bool sides = std::find(layout.begin(), layout.end(), Speaker::Sl) != layout.end();
		for (size_t t = 0; t < tracks.size(); ++t)
		{
			const Track& track = tracks[t];
			const bool speaker = track.type == g_speakers;
			const size_t object = t - std::min(t, static_cast<size_t>(bedChannels));
			const std::string name = speaker ? speakerName(layout[t]) : scene.objects[object].name;
			const std::string channelId = idOf("AC", track.type, track.channel);
			pugi::xml_node channel =
				named("audioChannelFormat", "audioChannelFormatID", channelId, "audioChannelFormatName", name);
			typed(channel, track.type);
			uint32_t number = 1;
			const auto addBlock = [&]
			{
				pugi::xml_node block = channel.append_child("audioBlockFormat");
				block.append_attribute("audioBlockFormatID") =
					(idOf("AB", track.type, track.channel) + "_" + hex(number++, 8)).c_str();
				return block;
			};
			if (speaker)
			{
				const SpeakerInfo info = speakerInfo(layout[t], sides);
				if (layout[t] == Speaker::Lfe)
				{
					pugi::xml_node frequency = channel.prepend_child("frequency");
					frequency.append_attribute("typeDefinition") = "lowPass";
					frequency.text().set("120");
				}
				const pugi::xml_node block = addBlock();
				add(block, "speakerLabel", info.label);
				addCoordinate(block, "azimuth", info.azimuth, 1);
				addCoordinate(block, "elevation", info.elevation, 1);
			}
			else
			{
				for (const Block& each : scene.objects[object].blocks)
				{
					pugi::xml_node block = addBlock();
					block.append_attribute("rtime") = timeText(each.start, scene.sampleRate).c_str();
					// Between the two times as they are written, so that this block ends where the next one starts.
					const auto units = [&scene](time::Samples at)
					{ return std::floor((static_cast<double>(at) / scene.sampleRate * 1e5) + 1e-6); };
					block.append_attribute("duration") =
						timeText(static_cast<time::Samples>(units(each.start + each.length) - units(each.start)), 1e5)
							.c_str();
					add(block, "cartesian", "1");
					addCoordinate(block, "X", each.position.x, 6);
					addCoordinate(block, "Y", each.position.y, 6);
					addCoordinate(block, "Z", each.position.z, 6);
					// Object Mode (p. 854): Object Size is the object's width, height and depth; Speaker Snap is a
					// channel lock to the closest speaker; active zones exclude the zones that are turned off.
					const Object& settings = scene.objects[object];
					if (!settings.speakerSnap && settings.objectSize > 0.0)
					{
						const std::string size = fixed(settings.objectSize / 100.0, 3);
						add(block, "width", size);
						add(block, "height", size);
						add(block, "depth", size);
					}
					if (settings.speakerSnap)
					{
						pugi::xml_node lock = block.append_child("channelLock");
						lock.append_attribute("maxDistance") = fixed(2.0, 3).c_str();
						lock.text().set("1");
					}
					if (settings.objectZones != g_objectZonesAll)
					{
						pugi::xml_node exclusion = block.append_child("zoneExclusion");
						struct Area
						{
							const char* name;
							ObjectZone zone;
							double minX, maxX, minY, maxY;
						};
						constexpr Area areas[] = {
							{"Front", ObjectZone::Front, -1.0, 1.0, 0.5, 1.0},
							{"Rear", ObjectZone::Rear, -1.0, 1.0, -1.0, -0.5},
							{"Left", ObjectZone::Left, -1.0, -0.5, -0.5, 0.5},
							{"Right", ObjectZone::Right, 0.5, 1.0, -0.5, 0.5},
						};
						for (const Area& area : areas)
						{
							if ((settings.objectZones & static_cast<uint8_t>(area.zone)) != 0)
								continue;
							pugi::xml_node zone = exclusion.append_child("zone");
							zone.append_attribute("minX") = fixed(area.minX, 3).c_str();
							zone.append_attribute("maxX") = fixed(area.maxX, 3).c_str();
							zone.append_attribute("minY") = fixed(area.minY, 3).c_str();
							zone.append_attribute("maxY") = fixed(area.maxY, 3).c_str();
							zone.append_attribute("minZ") = fixed(-1.0, 3).c_str();
							zone.append_attribute("maxZ") = fixed(1.0, 3).c_str();
							zone.text().set(area.name);
						}
					}
				}
			}

			const std::string streamId = idOf("AS", track.type, track.channel);
			const std::string trackId = idOf("AT", track.type, track.channel) + "_01";
			const auto pcm = [](pugi::xml_node node)
			{
				node.append_attribute("formatLabel") = "0001";
				node.append_attribute("formatDefinition") = "PCM";
			};
			const pugi::xml_node stream =
				named("audioStreamFormat", "audioStreamFormatID", streamId, "audioStreamFormatName", "PCM_" + name);
			pcm(stream);
			add(stream, "audioChannelFormatIDRef", channelId);
			add(stream, "audioTrackFormatIDRef", trackId);
			const pugi::xml_node trackFormat =
				named("audioTrackFormat", "audioTrackFormatID", trackId, "audioTrackFormatName", "PCM_" + name);
			pcm(trackFormat);
			add(trackFormat, "audioStreamFormatIDRef", streamId);

			pugi::xml_node uid = format.append_child("audioTrackUID");
			uid.append_attribute("UID") = trackUid(t).c_str();
			uid.append_attribute("sampleRate") = std::lround(scene.sampleRate);
			uid.append_attribute("bitDepth") = scene.bits;
			add(uid, "audioTrackFormatIDRef", trackId);
			add(uid, "audioPackFormatIDRef", idOf("AP", track.type, track.pack));
		}

		// Application-specific metadata goes in an audioFormatCustom element next to audioFormatExtended, whose
		// audioFormatCustomSet carries a unique type (ITU-R BS.2388-6, section 6.3); audioFormatExtended itself
		// holds only the standard's elements (BS.2076-3, table A1-60).
		pugi::xml_node customSet = formatElement.append_child("audioFormatCustom").append_child("audioFormatCustomSet");
		customSet.append_attribute("audioFormatCustomSetID") = "AFC_1001";
		customSet.append_attribute("audioFormatCustomSetName") = "GNUbase renderer trim and downmix";
		customSet.append_attribute("audioFormatCustomSetType") = "CUSTOM_SET_TYPE_GNUBASE_RENDERER_TRIM_DOWNMIX";
		customSet.append_attribute("audioFormatCustomSetVersion") = "1";
		pugi::xml_node trims = customSet.append_child("rendererTrimDownmix");
		trims.append_attribute("stereoMode") = scene.trimDownmix.stereoMode.c_str();
		trims.append_attribute("surround51Mode") = scene.trimDownmix.surround51Mode.c_str();
		const auto addDownmix = [&trims](const char* name, const AdmTrimBalance& balance)
		{
			pugi::xml_node node = trims.append_child("downmix");
			node.append_attribute("name") = name;
			node.append_attribute("automatic") = balance.automatic ? "1" : "0";
			node.append_attribute("surroundTrim") = fixed(balance.surroundTrim, 3).c_str();
			node.append_attribute("heightTrim") = fixed(balance.heightTrim, 3).c_str();
			node.append_attribute("overheadBalance") = fixed(balance.overheadBalance, 3).c_str();
			node.append_attribute("listenerBalance") = fixed(balance.listenerBalance, 3).c_str();
		};
		addDownmix("stereoDirect", scene.trimDownmix.stereoDirect);
		addDownmix("surround51Stereo", scene.trimDownmix.surround51Stereo);
		addDownmix("surround512", scene.trimDownmix.surround512);
		addDownmix("surround514", scene.trimDownmix.surround514);
		addDownmix("surround71", scene.trimDownmix.surround71);

		std::ostringstream text;
		document.save(text, "", pugi::format_raw, pugi::encoding_utf8);
		return text.str();
	}

	std::string chna(const Scene& scene)
	{
		const std::vector<Track> tracks = tracksOf(scene);
		std::string bytes;
		const auto number = [&bytes](size_t value)
		{
			bytes += static_cast<char>(value & 0xff);
			bytes += static_cast<char>((value >> 8) & 0xff);
		};
		number(tracks.size());
		number(tracks.size());
		for (size_t t = 0; t < tracks.size(); ++t)
		{
			number(t + 1);
			bytes += trackUid(t);                                                       // 12 characters
			bytes += idOf("AT", tracks[t].type, tracks[t].channel) + "_01";             // 14
			bytes += idOf("AP", tracks[t].type, tracks[t].pack) + std::string(1, '\0'); // 11 and a byte of padding
		}
		return bytes;
	}
}
