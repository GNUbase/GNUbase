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

	inline void putBig32(std::vector<uint8_t>& out, uint32_t value)
	{
		for (int i = 3; i >= 0; --i)
			out.push_back(static_cast<uint8_t>((value >> (8 * i)) & 0xff));
	}

	inline void setBig32(std::vector<uint8_t>& out, size_t at, uint32_t value)
	{
		for (int i = 0; i < 4; ++i)
			out[at + static_cast<size_t>(i)] = static_cast<uint8_t>((value >> (8 * (3 - i))) & 0xff);
	}

	inline std::vector<uint8_t> bigFullBox(const char* type, uint32_t flags, const std::vector<uint8_t>& content)
	{
		std::vector<uint8_t> payload;
		putBig32(payload, flags);
		payload.insert(payload.end(), content.begin(), content.end());
		return box(type, payload);
	}

	// An H.264 MP4 file with one video track: the given picture size, time scale and frame duration, and frames of
	// sample data in an mdat box. Its video is a placeholder avc1 sample entry, enough for the video header reader
	// and the audio replacement's copy; it is not decodable.
	inline std::vector<uint8_t> makeH264Mp4(
		int width, int height, uint32_t timescale, uint32_t frameDuration, uint32_t frames)
	{
		const uint32_t movieScale = 1000;
		const uint32_t movieDuration = static_cast<uint32_t>(
			(static_cast<uint64_t>(frames) * frameDuration * movieScale + timescale / 2) / timescale);

		std::vector<uint8_t> tkhd(84, 0);
		setBig32(tkhd, 12, 1); // track id
		setBig32(tkhd, 20, movieDuration);
		setBig32(tkhd, 76, static_cast<uint32_t>(width) << 16);
		setBig32(tkhd, 80, static_cast<uint32_t>(height) << 16);

		std::vector<uint8_t> mdhd(24, 0);
		setBig32(mdhd, 12, timescale);
		setBig32(mdhd, 16, frames * frameDuration);
		mdhd[20] = 0x55;
		mdhd[21] = 0xc4;

		std::vector<uint8_t> hdlr(24, 0);
		std::memcpy(hdlr.data() + 8, "vide", 4);

		std::vector<uint8_t> avc1(78, 0);
		avc1[7] = 1; // data reference index
		avc1[16] = static_cast<uint8_t>(width >> 8);
		avc1[17] = static_cast<uint8_t>(width);
		avc1[18] = static_cast<uint8_t>(height >> 8);
		avc1[19] = static_cast<uint8_t>(height);
		std::vector<uint8_t> stsd;
		putBig32(stsd, 1);
		const std::vector<uint8_t> sampleEntry = box("avc1", avc1);
		stsd.insert(stsd.end(), sampleEntry.begin(), sampleEntry.end());

		std::vector<uint8_t> stts;
		putBig32(stts, 1);
		putBig32(stts, frames);
		putBig32(stts, frameDuration);

		std::vector<uint8_t> stsc;
		putBig32(stsc, 1);
		putBig32(stsc, 1);
		putBig32(stsc, 1);
		putBig32(stsc, 1);

		std::vector<uint8_t> stsz;
		putBig32(stsz, 4);
		putBig32(stsz, frames);

		const std::vector<uint8_t> ftyp =
			box("ftyp", {'i', 's', 'o', 'm', 0, 0, 0, 0, 'i', 's', 'o', 'm', 'm', 'p', '4', '2'});
		const uint32_t chunkOffset = static_cast<uint32_t>(ftyp.size() + 8);
		std::vector<uint8_t> stco;
		putBig32(stco, 1);
		putBig32(stco, chunkOffset);

		const std::vector<uint8_t> vmhd = bigFullBox("vmhd", 1, std::vector<uint8_t>(8, 0));
		const std::vector<uint8_t> url = bigFullBox("url ", 1, {});
		std::vector<uint8_t> drefContent;
		putBig32(drefContent, 1);
		drefContent.insert(drefContent.end(), url.begin(), url.end());
		const std::vector<uint8_t> dref = bigFullBox("dref", 0, drefContent);
		const std::vector<uint8_t> dinf = box("dinf", dref);

		std::vector<uint8_t> stblContent;
		for (const std::vector<uint8_t>& part : {bigFullBox("stsd", 0, stsd), bigFullBox("stts", 0, stts),
				 bigFullBox("stsc", 0, stsc), bigFullBox("stsz", 0, stsz), bigFullBox("stco", 0, stco)})
			stblContent.insert(stblContent.end(), part.begin(), part.end());
		const std::vector<uint8_t> stbl = box("stbl", stblContent);
		std::vector<uint8_t> minfContent = vmhd;
		minfContent.insert(minfContent.end(), dinf.begin(), dinf.end());
		minfContent.insert(minfContent.end(), stbl.begin(), stbl.end());
		const std::vector<uint8_t> minf = box("minf", minfContent);

		std::vector<uint8_t> mdiaContent = box("mdhd", mdhd);
		const std::vector<uint8_t> handler = box("hdlr", hdlr);
		mdiaContent.insert(mdiaContent.end(), handler.begin(), handler.end());
		mdiaContent.insert(mdiaContent.end(), minf.begin(), minf.end());
		const std::vector<uint8_t> mdia = box("mdia", mdiaContent);

		std::vector<uint8_t> trakContent = box("tkhd", tkhd);
		trakContent.insert(trakContent.end(), mdia.begin(), mdia.end());
		const std::vector<uint8_t> trak = box("trak", trakContent);

		std::vector<uint8_t> mvhd(100, 0);
		setBig32(mvhd, 12, movieScale);
		setBig32(mvhd, 16, movieDuration);
		setBig32(mvhd, 20, 0x00010000);
		mvhd[24] = 0x01;
		setBig32(mvhd, 36, 0x00010000);
		setBig32(mvhd, 52, 0x00010000);
		setBig32(mvhd, 68, 0x40000000);
		setBig32(mvhd, 96, 2);
		std::vector<uint8_t> moovContent = box("mvhd", mvhd);
		moovContent.insert(moovContent.end(), trak.begin(), trak.end());
		const std::vector<uint8_t> moov = box("moov", moovContent);

		const std::vector<uint8_t> mdat = box("mdat", std::vector<uint8_t>(static_cast<size_t>(frames) * 4, 0));
		std::vector<uint8_t> out = ftyp;
		out.insert(out.end(), mdat.begin(), mdat.end());
		out.insert(out.end(), moov.begin(), moov.end());
		return out;
	}

	inline void writeBytes(const std::filesystem::path& path, const std::vector<uint8_t>& bytes)
	{
		std::ofstream out(path, std::ios::binary);
		out.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
	}
}
