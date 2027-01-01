// SPDX-License-Identifier: GPL-3.0-or-later
#include "engine/audio/mixdownchunks.h"

#include <pugixml.hpp>

#include <algorithm>
#include <cmath>
#include <locale>
#include <sstream>

namespace gnubase::engine
{
	namespace
	{
		void add(pugi::xml_node& parent, const char* name, const std::string& value)
		{
			parent.append_child(name).text().set(value.c_str());
		}

		// 0.1% slow rates count 1000 frames in 1001 nominal ones.
		std::string rateText(const time::FrameRate& rate)
		{
			return std::to_string(rate.framesPerSecond * (rate.pullDown ? 1000 : 1)) + (rate.pullDown ? "/1001" : "/1");
		}

		std::string functionOf(const IxmlInfo& info, size_t channel)
		{
			if (info.speakers.size() == 2 && info.speakers[0] == "L" && info.speakers[1] == "R")
			{
				if (info.dualMono)
					return channel == 0 ? "L-MIX" : "R-MIX";
				return channel == 0 ? "LEFT" : "RIGHT";
			}
			return info.speakers[channel];
		}
	}

	std::string ixmlDocument(const IxmlInfo& info)
	{
		pugi::xml_document document;
		pugi::xml_node declaration = document.append_child(pugi::node_declaration);
		declaration.append_attribute("version") = "1.0";
		declaration.append_attribute("encoding") = "UTF-8";
		pugi::xml_node root = document.append_child("BWFXML");
		add(root, "IXML_VERSION", "3.01");
		add(root, "PROJECT", info.project);

		pugi::xml_node speed = root.append_child("SPEED");
		const std::string rate = rateText(info.frameRate);
		const std::string sampleRate = std::to_string(std::lround(info.sampleRate));
		add(speed, "MASTER_SPEED", rate);
		add(speed, "CURRENT_SPEED", rate);
		add(speed, "TIMECODE_RATE", rate);
		add(speed, "TIMECODE_FLAG", info.frameRate.dropFrame ? "DF" : "NDF");
		add(speed, "FILE_SAMPLE_RATE", sampleRate);
		add(speed, "AUDIO_BIT_DEPTH", std::to_string(info.bits));
		add(speed, "DIGITIZER_SAMPLE_RATE", sampleRate);
		add(speed, "TIMESTAMP_SAMPLES_SINCE_MIDNIGHT_HI", std::to_string(info.timeReference >> 32));
		add(speed, "TIMESTAMP_SAMPLES_SINCE_MIDNIGHT_LO", std::to_string(info.timeReference & 0xffffffff));
		add(speed, "TIMESTAMP_SAMPLE_RATE", sampleRate);

		pugi::xml_node tracks = root.append_child("TRACK_LIST");
		add(tracks, "TRACK_COUNT", std::to_string(info.speakers.size()));
		for (size_t i = 0; i < info.speakers.size(); ++i)
		{
			pugi::xml_node track = tracks.append_child("TRACK");
			const std::string index = std::to_string(i + 1);
			add(track, "CHANNEL_INDEX", index);
			add(track, "INTERLEAVE_INDEX", index);
			add(track, "NAME", info.track);
			add(track, "FUNCTION", functionOf(info, i));
		}

		pugi::xml_node bext = root.append_child("BEXT");
		add(bext, "BWF_ORIGINATOR", info.author);

		pugi::xml_node aswg = root.append_child("ASWG");
		add(aswg, "project", info.project);
		add(aswg, "originator", info.author);
		if (info.tempo)
		{
			std::ostringstream tempo; // the shortest form: 120, 97.5
			tempo.imbue(std::locale::classic());
			tempo.precision(9);
			tempo << *info.tempo;
			add(aswg, "tempo", tempo.str());
			add(aswg, "timeSig", info.signature);
		}

		std::ostringstream text;
		document.save(text, "", pugi::format_raw, pugi::encoding_utf8);
		return text.str();
	}

	void addFileMarkers(std::vector<FileMarker>& markers, const FileMarker& marker,
		const std::vector<FileSegment>& segments, double ratio)
	{
		const auto inFile = [ratio](time::Samples position)
		{ return static_cast<time::Samples>(std::llround(static_cast<double>(position) * ratio)); };
		for (const FileSegment& segment : segments)
		{
			const time::Samples start = std::max(marker.position, segment.start);
			const time::Samples end = std::min(marker.position + marker.length, segment.end);
			if (marker.length > 0 ? end <= start : marker.position < segment.start || marker.position >= segment.end)
				continue;
			FileMarker placed = marker;
			placed.position = inFile(start - segment.start + segment.at);
			placed.length = marker.length > 0 ? inFile(end - segment.start + segment.at) - placed.position : 0;
			markers.push_back(std::move(placed));
		}
	}
}
