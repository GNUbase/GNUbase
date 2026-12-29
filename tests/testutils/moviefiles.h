// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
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

	inline void setBig64(std::vector<uint8_t>& out, size_t at, uint64_t value)
	{
		for (int i = 0; i < 8; ++i)
			out[at + static_cast<size_t>(i)] = static_cast<uint8_t>((value >> (8 * (7 - i))) & 0xff);
	}

	inline uint64_t getBig64(const std::vector<uint8_t>& bytes, size_t at)
	{
		uint64_t value = 0;
		for (int i = 0; i < 8; ++i)
			value = (value << 8U) | bytes[at + static_cast<size_t>(i)];
		return value;
	}

	inline uint32_t getBig32(const std::vector<uint8_t>& bytes, size_t at)
	{
		return (static_cast<uint32_t>(bytes[at]) << 24U) | (static_cast<uint32_t>(bytes[at + 1]) << 16U) |
			(static_cast<uint32_t>(bytes[at + 2]) << 8U) | static_cast<uint32_t>(bytes[at + 3]);
	}

	inline uint32_t boxType(const char* text)
	{
		return (static_cast<uint32_t>(static_cast<uint8_t>(text[0])) << 24U) |
			(static_cast<uint32_t>(static_cast<uint8_t>(text[1])) << 16U) |
			(static_cast<uint32_t>(static_cast<uint8_t>(text[2])) << 8U) |
			static_cast<uint32_t>(static_cast<uint8_t>(text[3]));
	}

	// A track header (tkhd) box of the given track id and duration, version 1 when the duration needs 64 bits.
	inline std::vector<uint8_t> makeTkhd(
		uint32_t trackId, uint64_t duration, uint32_t width = 0, uint32_t height = 0, bool audio = false)
	{
		const bool wide = duration > 0xffffffffULL;
		std::vector<uint8_t> tkhd(wide ? 96 : 84, 0);
		if (wide)
		{
			tkhd[0] = 1; // version 1
			setBig32(tkhd, 20, trackId);
			setBig64(tkhd, 28, duration);
			if (audio)
				tkhd[36 + 12] = 0x01; // volume 1.0 (at 48 in a version 1 tkhd)
			setBig32(tkhd, 88, width << 16);
			setBig32(tkhd, 92, height << 16);
		}
		else
		{
			setBig32(tkhd, 12, trackId);
			setBig32(tkhd, 20, static_cast<uint32_t>(duration));
			if (audio)
				tkhd[36] = 0x01; // volume 1.0
			setBig32(tkhd, 76, width << 16);
			setBig32(tkhd, 80, height << 16);
		}
		return box("tkhd", tkhd);
	}

	// A media header (mdhd) box of the given time scale and duration, version 1 when the duration needs 64 bits.
	inline std::vector<uint8_t> makeMdhd(uint32_t timescale, uint64_t duration)
	{
		const bool wide = duration > 0xffffffffULL;
		std::vector<uint8_t> mdhd(wide ? 36 : 24, 0);
		if (wide)
		{
			mdhd[0] = 1; // version 1
			setBig32(mdhd, 20, timescale);
			setBig64(mdhd, 24, duration);
			mdhd[32] = 0x55;
			mdhd[33] = 0xc4;
		}
		else
		{
			setBig32(mdhd, 12, timescale);
			setBig32(mdhd, 16, static_cast<uint32_t>(duration));
			mdhd[20] = 0x55;
			mdhd[21] = 0xc4;
		}
		return box("mdhd", mdhd);
	}

	inline uint64_t scaleMovieTicks(uint64_t ticks, uint32_t fromScale, uint32_t toScale)
	{
		const uint64_t whole = (ticks / fromScale) * toScale;
		const uint64_t remainder = ticks % fromScale;
		return whole + (((remainder * toScale) + (fromScale / 2)) / fromScale);
	}

	struct H264Mp4Options
	{
		int width = 320;
		int height = 240;
		uint32_t timescale = 1000; // the video track's media time scale, which its frame durations use
		uint32_t frameDuration = 40;
		uint32_t frames = 50;
		uint32_t movieScale = 1000;     // the movie header's and track headers' time scale
		bool fileType = true;           // put a file type box in front, as MP4 files have
		uint32_t oldAudioSeconds = 0;   // an audio track of this many seconds (longer than the pictures)
		bool timecodeReference = false; // the video track's tref box, pointing to a timecode track
	};

	// An H.264 MP4 (or, without a file type box, MOV) file with one video track: the given picture size, time scale
	// and frame duration, and frames of sample data in an mdat box. Optionally an old audio track, longer than the
	// pictures, whose samples are a fixed marker pattern, and a tref box in the video track. Its video is a
	// placeholder avc1 sample entry, enough for the video header reader and the audio replacement's copy; it is not
	// decodable.
	inline std::vector<uint8_t> makeH264Mp4(const H264Mp4Options& options)
	{
		const uint64_t videoTicks = static_cast<uint64_t>(options.frames) * options.frameDuration;
		const uint64_t videoMovieDuration = scaleMovieTicks(videoTicks, options.timescale, options.movieScale);
		const uint32_t oldAudioRate = 48000;
		const uint64_t oldAudioTicks = static_cast<uint64_t>(options.oldAudioSeconds) * oldAudioRate;
		const uint64_t oldAudioMovieDuration = static_cast<uint64_t>(options.oldAudioSeconds) * options.movieScale;
		const uint64_t movieDuration = std::max(videoMovieDuration, oldAudioMovieDuration);

		const std::vector<uint8_t> ftyp = options.fileType
			? box("ftyp", {'i', 's', 'o', 'm', 0, 0, 0, 0, 'i', 's', 'o', 'm', 'm', 'p', '4', '2'})
			: std::vector<uint8_t>{};
		const std::vector<uint8_t> videoData(static_cast<size_t>(options.frames) * 4, 0);
		// The old audio's samples: a marker that the replacement must not copy, four bytes per sample.
		constexpr char marker[] = "OLDAUDIO";
		std::vector<uint8_t> oldAudioData(64, 0);
		for (size_t i = 0; i < oldAudioData.size(); ++i)
			oldAudioData[i] = static_cast<uint8_t>(marker[i % (sizeof(marker) - 1)]);

		std::vector<uint8_t> mdatContent = videoData;
		const auto videoChunkOffset = static_cast<uint64_t>(ftyp.size() + 8);
		const uint64_t oldAudioChunkOffset = videoChunkOffset + videoData.size();
		if (options.oldAudioSeconds > 0)
			mdatContent.insert(mdatContent.end(), oldAudioData.begin(), oldAudioData.end());

		std::vector<uint8_t> videoStsd;
		putBig32(videoStsd, 1);
		{
			std::vector<uint8_t> avc1(78, 0);
			avc1[7] = 1; // data reference index
			avc1[16] = static_cast<uint8_t>(options.width >> 8);
			avc1[17] = static_cast<uint8_t>(options.width);
			avc1[18] = static_cast<uint8_t>(options.height >> 8);
			avc1[19] = static_cast<uint8_t>(options.height);
			const std::vector<uint8_t> sampleEntry = box("avc1", avc1);
			videoStsd.insert(videoStsd.end(), sampleEntry.begin(), sampleEntry.end());
		}
		std::vector<uint8_t> videoStts;
		putBig32(videoStts, 1);
		putBig32(videoStts, options.frames);
		putBig32(videoStts, options.frameDuration);
		std::vector<uint8_t> videoStsc;
		putBig32(videoStsc, 1);
		putBig32(videoStsc, 1);
		putBig32(videoStsc, options.frames);
		putBig32(videoStsc, 1);
		std::vector<uint8_t> videoStsz;
		putBig32(videoStsz, 4);
		putBig32(videoStsz, options.frames);
		std::vector<uint8_t> videoStco;
		putBig32(videoStco, 1);
		putBig32(videoStco, static_cast<uint32_t>(videoChunkOffset));

		std::vector<uint8_t> videoTrakContent = makeTkhd(
			1, videoMovieDuration, static_cast<uint32_t>(options.width), static_cast<uint32_t>(options.height));
		if (options.timecodeReference)
		{
			const std::vector<uint8_t> tmcd = box("tmcd", {0, 0, 0, 1});
			const std::vector<uint8_t> tref = box("tref", tmcd);
			videoTrakContent.insert(videoTrakContent.end(), tref.begin(), tref.end());
		}
		{
			const std::vector<uint8_t> mdhd = makeMdhd(options.timescale, videoTicks);
			std::vector<uint8_t> hdlr(24, 0);
			std::memcpy(hdlr.data() + 8, "vide", 4);
			const std::vector<uint8_t> vmhd = bigFullBox("vmhd", 1, std::vector<uint8_t>(8, 0));
			const std::vector<uint8_t> url = bigFullBox("url ", 1, {});
			std::vector<uint8_t> drefContent;
			putBig32(drefContent, 1);
			drefContent.insert(drefContent.end(), url.begin(), url.end());
			const std::vector<uint8_t> dref = bigFullBox("dref", 0, drefContent);
			const std::vector<uint8_t> dinf = box("dinf", dref);
			std::vector<uint8_t> stblContent;
			for (const std::vector<uint8_t>& part :
				{bigFullBox("stsd", 0, videoStsd), bigFullBox("stts", 0, videoStts), bigFullBox("stsc", 0, videoStsc),
					bigFullBox("stsz", 0, videoStsz), bigFullBox("stco", 0, videoStco)})
				stblContent.insert(stblContent.end(), part.begin(), part.end());
			const std::vector<uint8_t> stbl = box("stbl", stblContent);
			std::vector<uint8_t> minfContent = vmhd;
			minfContent.insert(minfContent.end(), dinf.begin(), dinf.end());
			minfContent.insert(minfContent.end(), stbl.begin(), stbl.end());
			const std::vector<uint8_t> minf = box("minf", minfContent);
			std::vector<uint8_t> mdiaContent = mdhd;
			const std::vector<uint8_t> handler = box("hdlr", hdlr);
			mdiaContent.insert(mdiaContent.end(), handler.begin(), handler.end());
			mdiaContent.insert(mdiaContent.end(), minf.begin(), minf.end());
			const std::vector<uint8_t> mdia = box("mdia", mdiaContent);
			videoTrakContent.insert(videoTrakContent.end(), mdia.begin(), mdia.end());
		}
		const std::vector<uint8_t> videoTrak = box("trak", videoTrakContent);

		std::vector<uint8_t> moovContent = box("mvhd",
			[&]
			{
				const bool wide = movieDuration > 0xffffffffULL;
				std::vector<uint8_t> mvhd(wide ? 112 : 100, 0);
				if (wide)
				{
					mvhd[0] = 1; // version 1
					setBig32(mvhd, 20, options.movieScale);
					setBig64(mvhd, 24, movieDuration);
					setBig32(mvhd, 32, 0x00010000);
					mvhd[36] = 0x01;
					setBig32(mvhd, 48, 0x00010000);
					setBig32(mvhd, 64, 0x00010000);
					setBig32(mvhd, 80, 0x40000000);
					setBig32(mvhd, 108, options.oldAudioSeconds > 0 ? 3 : 2);
				}
				else
				{
					setBig32(mvhd, 12, options.movieScale);
					setBig32(mvhd, 16, static_cast<uint32_t>(movieDuration));
					setBig32(mvhd, 20, 0x00010000);
					mvhd[24] = 0x01;
					setBig32(mvhd, 36, 0x00010000);
					setBig32(mvhd, 52, 0x00010000);
					setBig32(mvhd, 68, 0x40000000);
					setBig32(mvhd, 96, options.oldAudioSeconds > 0 ? 3 : 2);
				}
				return mvhd;
			}());
		moovContent.insert(moovContent.end(), videoTrak.begin(), videoTrak.end());

		if (options.oldAudioSeconds > 0)
		{
			std::vector<uint8_t> audioTrakContent = makeTkhd(2, oldAudioMovieDuration, 0, 0, true);
			{
				const std::vector<uint8_t> mdhd = makeMdhd(oldAudioRate, oldAudioTicks);
				std::vector<uint8_t> hdlr(24, 0);
				std::memcpy(hdlr.data() + 8, "soun", 4);
				std::vector<uint8_t> stsdContent;
				putBig32(stsdContent, 1);
				std::vector<uint8_t> entry(28, 0);
				entry[7] = 1;                                                // data reference index
				const std::vector<uint8_t> sampleEntry = box("mp4a", entry); // no esds: the reader's fallback
				stsdContent.insert(stsdContent.end(), sampleEntry.begin(), sampleEntry.end());
				std::vector<uint8_t> stts;
				putBig32(stts, 1);
				putBig32(stts, 1);
				putBig32(stts, static_cast<uint32_t>(oldAudioTicks));
				std::vector<uint8_t> stsc;
				putBig32(stsc, 1);
				putBig32(stsc, 1);
				putBig32(stsc, 1);
				putBig32(stsc, 1);
				std::vector<uint8_t> stsz;
				putBig32(stsz, static_cast<uint32_t>(oldAudioData.size()));
				putBig32(stsz, 1);
				std::vector<uint8_t> stco;
				putBig32(stco, 1);
				putBig32(stco, static_cast<uint32_t>(oldAudioChunkOffset));
				std::vector<uint8_t> stblContent;
				for (const std::vector<uint8_t>& part :
					{bigFullBox("stsd", 0, stsdContent), bigFullBox("stts", 0, stts), bigFullBox("stsc", 0, stsc),
						bigFullBox("stsz", 0, stsz), bigFullBox("stco", 0, stco)})
					stblContent.insert(stblContent.end(), part.begin(), part.end());
				const std::vector<uint8_t> stbl = box("stbl", stblContent);
				const std::vector<uint8_t> smhd = bigFullBox("smhd", 0, std::vector<uint8_t>(4, 0));
				std::vector<uint8_t> minfContent = smhd;
				minfContent.insert(minfContent.end(), stbl.begin(), stbl.end());
				const std::vector<uint8_t> minf = box("minf", minfContent);
				std::vector<uint8_t> mdiaContent = mdhd;
				const std::vector<uint8_t> handler = box("hdlr", hdlr);
				mdiaContent.insert(mdiaContent.end(), handler.begin(), handler.end());
				mdiaContent.insert(mdiaContent.end(), minf.begin(), minf.end());
				const std::vector<uint8_t> mdia = box("mdia", mdiaContent);
				audioTrakContent.insert(audioTrakContent.end(), mdia.begin(), mdia.end());
			}
			const std::vector<uint8_t> audioTrak = box("trak", audioTrakContent);
			moovContent.insert(moovContent.end(), audioTrak.begin(), audioTrak.end());
		}
		const std::vector<uint8_t> moov = box("moov", moovContent);
		const std::vector<uint8_t> mdat = box("mdat", mdatContent);
		std::vector<uint8_t> out = ftyp;
		out.insert(out.end(), mdat.begin(), mdat.end());
		out.insert(out.end(), moov.begin(), moov.end());
		return out;
	}

	inline std::vector<uint8_t> makeH264Mp4(
		int width, int height, uint32_t timescale, uint32_t frameDuration, uint32_t frames)
	{
		H264Mp4Options options;
		options.width = width;
		options.height = height;
		options.timescale = timescale;
		options.frameDuration = frameDuration;
		options.frames = frames;
		return makeH264Mp4(options);
	}

	// A box found in a file's bytes: its type, the start and end of its payload.
	struct TestBox
	{
		uint32_t type = 0;
		size_t payload = 0;
		size_t end = 0;
	};

	inline std::vector<TestBox> readBoxes(const std::vector<uint8_t>& bytes, size_t begin, size_t end)
	{
		std::vector<TestBox> boxes;
		size_t at = begin;
		while (at + 8 <= end)
		{
			uint64_t size = getBig32(bytes, at);
			const uint32_t type = getBig32(bytes, at + 4);
			size_t header = 8;
			if (size == 1)
			{
				if (at + 16 > end)
					break;
				size = getBig64(bytes, at + 8);
				header = 16;
			}
			else if (size == 0)
			{
				size = end - at;
			}
			if (size < header || size > end - at)
				break;
			boxes.push_back({type, at + header, at + static_cast<size_t>(size)});
			at += static_cast<size_t>(size);
		}
		return boxes;
	}

	inline const TestBox* findTestBox(const std::vector<TestBox>& boxes, const char* type)
	{
		const uint32_t wanted = boxType(type);
		for (const TestBox& box : boxes)
			if (box.type == wanted)
				return &box;
		return nullptr;
	}

	// The handler types of a movie file's tracks, such as "vide" and "soun".
	inline std::vector<std::string> movieTrackHandlers(const std::vector<uint8_t>& file)
	{
		std::vector<std::string> handlers;
		const std::vector<TestBox> tops = readBoxes(file, 0, file.size());
		const TestBox* moov = findTestBox(tops, "moov");
		if (moov == nullptr)
			return handlers;
		const std::vector<TestBox> movieBoxes = readBoxes(file, moov->payload, moov->end);
		for (const TestBox& trak : movieBoxes)
		{
			if (trak.type != boxType("trak"))
				continue;
			const std::vector<TestBox> trackBoxes = readBoxes(file, trak.payload, trak.end);
			const TestBox* mdia = findTestBox(trackBoxes, "mdia");
			if (mdia == nullptr)
				continue;
			const std::vector<TestBox> mediaBoxes = readBoxes(file, mdia->payload, mdia->end);
			const TestBox* hdlr = findTestBox(mediaBoxes, "hdlr");
			if (hdlr == nullptr || hdlr->payload + 12 > hdlr->end)
				continue;
			handlers.emplace_back(reinterpret_cast<const char*>(file.data() + hdlr->payload + 8), 4);
		}
		return handlers;
	}

	// The movie header's time scale and duration in its ticks.
	inline std::pair<uint32_t, uint64_t> movieHeaderTimes(const std::vector<uint8_t>& file)
	{
		const std::vector<TestBox> tops = readBoxes(file, 0, file.size());
		const TestBox* moov = findTestBox(tops, "moov");
		if (moov == nullptr)
			return {0, 0};
		const std::vector<TestBox> movieBoxes = readBoxes(file, moov->payload, moov->end);
		const TestBox* mvhd = findTestBox(movieBoxes, "mvhd");
		if (mvhd == nullptr)
			return {0, 0};
		const bool wide = mvhd->payload < mvhd->end && file[mvhd->payload] == 1;
		const size_t scaleAt = mvhd->payload + (wide ? 20 : 12);
		const size_t durationAt = mvhd->payload + (wide ? 24 : 16);
		if (durationAt + (wide ? 8 : 4) > mvhd->end)
			return {0, 0};
		const uint32_t scale = getBig32(file, scaleAt);
		const uint64_t duration = wide ? getBig64(file, durationAt) : getBig32(file, durationAt);
		return {scale, duration};
	}

	inline std::vector<uint8_t> readBytes(const std::filesystem::path& path)
	{
		std::ifstream in(path, std::ios::binary);
		return std::vector<uint8_t>(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
	}

	inline bool containsBytes(const std::vector<uint8_t>& bytes, const char* text)
	{
		const auto length = static_cast<std::ptrdiff_t>(std::strlen(text));
		return std::search(bytes.begin(), bytes.end(), text, text + length) != bytes.end();
	}

	inline void writeBytes(const std::filesystem::path& path, const std::vector<uint8_t>& bytes)
	{
		std::ofstream out(path, std::ios::binary);
		out.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
	}
}
