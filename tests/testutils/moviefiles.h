// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <utility>
#include <vector>

// Minimal AVI and MOV/MP4 files for the video header tests (#198): their container headers enough for
// detail::readVideoStream, with a PCM audio stream where the audio reader has to open them too.
namespace gnubase::test
{
	inline void put32(std::vector<uint8_t>& out, uint32_t value)
	{
		for (int i = 0; i < 4; ++i)
			out.push_back(static_cast<uint8_t>((value >> (8 * i)) & 0xff));
	}

	inline void putBytes(std::vector<uint8_t>& out, const char* text)
	{
		out.insert(out.end(), text, text + std::strlen(text));
	}

	// An AVI chunk: id, size, content, padded to an even size.
	inline void chunk(std::vector<uint8_t>& out, const char* id, const std::vector<uint8_t>& content)
	{
		putBytes(out, id);
		put32(out, static_cast<uint32_t>(content.size()));
		out.insert(out.end(), content.begin(), content.end());
		if (content.size() % 2 != 0)
			out.push_back(0);
	}

	inline void list(std::vector<uint8_t>& out, const char* id, const std::vector<uint8_t>& content)
	{
		std::vector<uint8_t> listContent;
		putBytes(listContent, id);
		listContent.insert(listContent.end(), content.begin(), content.end());
		chunk(out, "LIST", listContent);
	}

	inline std::vector<uint8_t> strh(const char* type, uint32_t scale, uint32_t rate, uint32_t length)
	{
		std::vector<uint8_t> out(56, 0);
		std::memcpy(out.data(), type, 4);
		auto at = [&out](size_t offset, uint32_t value)
		{
			for (int i = 0; i < 4; ++i)
				out[offset + i] = static_cast<uint8_t>((value >> (8 * i)) & 0xff);
		};
		at(20, scale);
		at(24, rate);
		at(32, length);
		return out;
	}

	// An AVI file with a video stream of the given size, frame rate and frame count, and a PCM audio stream of one
	// second, so that the audio reader opens it too.
	inline std::vector<uint8_t> makeAvi(
		int width, int height, uint32_t scale, uint32_t rate, uint32_t frames, uint32_t audioSampleRate = 48000)
	{
		std::vector<uint8_t> videoStrf(40, 0);
		auto at32 = [&videoStrf](size_t offset, uint32_t value)
		{
			for (int i = 0; i < 4; ++i)
				videoStrf[offset + i] = static_cast<uint8_t>((value >> (8 * i)) & 0xff);
		};
		at32(0, 40);
		at32(4, static_cast<uint32_t>(width));
		at32(8, static_cast<uint32_t>(height));
		videoStrf[12] = 1;  // planes
		videoStrf[14] = 24; // bits

		std::vector<uint8_t> audioStrf(16, 0);
		auto a32 = [&audioStrf](size_t offset, uint32_t value)
		{
			for (int i = 0; i < 4; ++i)
				audioStrf[offset + i] = static_cast<uint8_t>((value >> (8 * i)) & 0xff);
		};
		a32(0, 1);                   // PCM
		audioStrf[2] = 2;            // channels
		a32(4, audioSampleRate);     // sample rate
		a32(8, audioSampleRate * 4); // byte rate
		audioStrf[12] = 4;           // block align
		audioStrf[14] = 16;          // bits

		std::vector<uint8_t> videoStrl;
		chunk(videoStrl, "strh", strh("vids", scale, rate, frames));
		chunk(videoStrl, "strf", videoStrf);
		std::vector<uint8_t> audioStrl;
		chunk(audioStrl, "strh", strh("auds", 1, audioSampleRate, audioSampleRate));
		chunk(audioStrl, "strf", audioStrf);

		std::vector<uint8_t> hdrl;
		chunk(hdrl, "avih", std::vector<uint8_t>(56, 0));
		list(hdrl, "strl", videoStrl);
		list(hdrl, "strl", audioStrl);

		std::vector<uint8_t> movi;
		chunk(movi, "01wb", std::vector<uint8_t>(static_cast<size_t>(audioSampleRate) * 4, 0)); // one second of silence
		std::vector<uint8_t> moviList;
		list(moviList, "movi", movi);

		std::vector<uint8_t> aviBody;
		putBytes(aviBody, "AVI ");
		list(aviBody, "hdrl", hdrl);
		aviBody.insert(aviBody.end(), moviList.begin(), moviList.end());
		std::vector<uint8_t> out;
		chunk(out, "RIFF", aviBody);
		return out;
	}

	// An MP4 box: size (big-endian), type, content.
	inline std::vector<uint8_t> box(const char* type, const std::vector<uint8_t>& content)
	{
		std::vector<uint8_t> out;
		const auto size = static_cast<uint32_t>(content.size() + 8);
		out.reserve(static_cast<size_t>(size));
		for (int i = 0; i < 4; ++i)
			out.push_back(static_cast<uint8_t>((size >> (8 * (3 - i))) & 0xff));
		putBytes(out, type);
		out.insert(out.end(), content.begin(), content.end());
		return out;
	}

	// A MOV/MP4 file whose movie box has one video track: the given picture size, time scale and frame duration
	// runs (count, ticks each), which give the frame count and rate. No audio track: media.add reads a file with a
	// video stream only as a silent video file.
	inline std::vector<uint8_t> makeMp4Runs(
		int width, int height, uint32_t timescale, const std::vector<std::pair<uint32_t, uint32_t>>& runs)
	{
		std::vector<uint8_t> tkhd(84, 0);
		auto at = [&tkhd](size_t offset, uint32_t value)
		{
			for (int i = 0; i < 4; ++i)
				tkhd[offset + i] = static_cast<uint8_t>((value >> (8 * (3 - i))) & 0xff);
		};
		at(12, 1); // track id
		at(76, static_cast<uint32_t>(width) << 16);
		at(80, static_cast<uint32_t>(height) << 16);

		std::vector<uint8_t> mdhd(24, 0);
		auto md = [&mdhd](size_t offset, uint32_t value)
		{
			for (int i = 0; i < 4; ++i)
				mdhd[offset + i] = static_cast<uint8_t>((value >> (8 * (3 - i))) & 0xff);
		};
		md(12, timescale);
		uint32_t duration = 0;
		for (const auto& [count, delta] : runs)
			duration += count * delta;
		md(16, duration);

		std::vector<uint8_t> hdlr(24, 0);
		std::memcpy(hdlr.data() + 8, "vide", 4);

		std::vector<uint8_t> stts(8 + (runs.size() * 8), 0);
		auto st = [&stts](size_t offset, uint32_t value)
		{
			for (int i = 0; i < 4; ++i)
				stts[offset + i] = static_cast<uint8_t>((value >> (8 * (3 - i))) & 0xff);
		};
		st(4, static_cast<uint32_t>(runs.size()));
		for (size_t i = 0; i < runs.size(); ++i)
		{
			st(8 + (i * 8), runs[i].first);
			st(12 + (i * 8), runs[i].second);
		}

		const std::vector<uint8_t> minf = box("minf", box("stbl", box("stts", stts)));
		std::vector<uint8_t> mdiaContent = box("mdhd", mdhd);
		const std::vector<uint8_t> handler = box("hdlr", hdlr);
		mdiaContent.insert(mdiaContent.end(), handler.begin(), handler.end());
		mdiaContent.insert(mdiaContent.end(), minf.begin(), minf.end());
		const std::vector<uint8_t> mdia = box("mdia", mdiaContent);

		std::vector<uint8_t> trakContent = box("tkhd", tkhd);
		trakContent.insert(trakContent.end(), mdia.begin(), mdia.end());
		const std::vector<uint8_t> trak = box("trak", trakContent);

		const std::vector<uint8_t> moov = box("moov", trak);
		const std::vector<uint8_t> ftyp = box("ftyp", {'i', 's', 'o', 'm', 0, 0, 0, 0});

		std::vector<uint8_t> out = ftyp;
		out.insert(out.end(), moov.begin(), moov.end());
		return out;
	}

	// A MOV/MP4 file with one video track of equal frame durations: the given picture size, time scale, per-frame
	// duration and frame count.
	inline std::vector<uint8_t> makeMp4(
		int width, int height, uint32_t timescale, uint32_t frameDuration, uint32_t frames)
	{
		return makeMp4Runs(width, height, timescale, {{frames, frameDuration}});
	}

	inline void writeBytes(const std::filesystem::path& path, const std::vector<uint8_t>& bytes)
	{
		std::ofstream out(path, std::ios::binary);
		out.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
	}
}
