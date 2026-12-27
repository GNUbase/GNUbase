// SPDX-License-Identifier: GPL-3.0-or-later
// The video stream of a movie file (#198): readVideoStream reads the first video stream's header of a MOV, MP4 or AVI
// file, enough to know the size of its pictures, how many frames it has and the true rate they go by in real time.
// Decoding the pictures themselves needs a codec library GNUbase doesn't have yet. Everything here runs on the
// command thread or a job's thread, never on an audio thread.
#include "engine/audiofile/videoinfo.h"

#include "engine/audiofile/audiofile.h"
#include "engine/audiofile/file.h"
#include "engine/audiofile/moviecontainer.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <optional>
#include <vector>

namespace gnubase::engine::detail
{
	namespace
	{
		// A MOV or MP4 box's numbers are big-endian.
		uint32_t big(const uint8_t* bytes, int count)
		{
			uint32_t value = 0;
			for (int i = 0; i < count; ++i)
				value = (value << 8U) | bytes[i];
			return value;
		}

		bool readAt(std::FILE* file, int64_t at, uint8_t* bytes, size_t size)
		{
			return seekFile(file, at, SEEK_SET) && std::fread(bytes, 1, size, file) == size;
		}

		// The first video stream of a MOV or MP4 file's movie box: its track's tkhd (picture size), mdhd (time scale)
		// and stts (frame durations, whose whole run gives the rate, and whose spread tells a variable one). False if
		// the track has no video stream.
		bool readVideoTrack(const View& trak, VideoStream& video)
		{
			const std::optional<View> mdia = findBox(trak, fourcc("mdia"));
			if (!mdia)
				return false;
			const std::optional<View> handler = findBox(*mdia, fourcc("hdlr"));
			if (!handler || handler->u32(8) != fourcc("vide"))
				return false;
			const std::optional<View> header = findBox(trak, fourcc("tkhd"));
			const std::optional<View> media = findBox(*mdia, fourcc("mdhd"));
			if (!header || !media)
				return false;
			// tkhd: the picture's width and height at its end, as 16.16 fixed point, after the version's times.
			const size_t widthAt = header->u8(0) == 1 ? 88 : 76;
			video.width = static_cast<int>(header->u32(widthAt) >> 16);
			video.height = static_cast<int>(header->u32(widthAt + 4) >> 16);
			// mdhd: the media's time scale and, after it, the duration in it.
			const bool longForm = media->u8(0) == 1;
			const uint32_t scale = media->u32(longForm ? 20 : 12);
			if (scale == 0)
				return false;
			const std::optional<View> minf = findBox(*mdia, fourcc("minf"));
			const std::optional<View> stbl = minf ? findBox(*minf, fourcc("stbl")) : std::nullopt;
			const std::optional<View> times = stbl ? findBox(*stbl, fourcc("stts")) : std::nullopt;
			if (!times || times->size < 8)
				return false;
			const uint32_t entries = times->u32(4);
			if (entries == 0)
				return false;
			int64_t frames = 0;
			int64_t duration = 0;
			uint32_t shortest = 0;
			uint32_t longest = 0;
			for (uint32_t i = 0; i < entries && 16 + (i * 8ULL) <= times->size; ++i)
			{
				const uint32_t count = times->u32(8 + (i * 8ULL));
				const uint32_t delta = times->u32(12 + (i * 8ULL));
				if (count == 0)
					continue;
				if (delta == 0)
					return false;
				frames += count;
				duration += static_cast<int64_t>(count) * delta;
				shortest = shortest == 0 ? delta : std::min(shortest, delta);
				longest = std::max(longest, delta);
			}
			if (frames <= 0 || duration <= 0)
				return false;
			video.frames = frames;
			video.framesPerSecond = static_cast<double>(frames) * scale / static_cast<double>(duration);
			// Durations rounded to whole ticks differ by one at most at a constant rate; more is a variable rate.
			video.variableFrameRate = longest - shortest > 1;
			return video.width > 0 && video.height > 0 && video.frames > 0 && video.framesPerSecond > 0.0;
		}

		// A MOV or MP4 file's movie box, read whole (at most this much of it), and its first video stream.
		std::optional<VideoStream> mp4VideoStream(std::FILE* file, int64_t fileSize)
		{
			std::vector<uint8_t> movie;
			int64_t at = 0;
			while (at + 8 <= fileSize && movie.empty())
			{
				std::array<uint8_t, 16> header{};
				if (!readAt(file, at, header.data(), 8))
					return std::nullopt;
				uint64_t size = big(header.data(), 4);
				const uint32_t type = big(header.data() + 4, 4);
				size_t boxHeader = 8;
				if (size == 1)
				{
					if (!readAt(file, at + 8, header.data(), 8))
						return std::nullopt;
					size = (static_cast<uint64_t>(big(header.data(), 4)) << 32U) | big(header.data() + 4, 4);
					boxHeader = 16;
				}
				else if (size == 0)
				{
					size = static_cast<uint64_t>(fileSize - at);
				}
				if (size < boxHeader || size > static_cast<uint64_t>(fileSize - at))
					return std::nullopt;
				if (type == fourcc("moov"))
				{
					// A movie box is read whole, unless a damaged file makes it huge.
					constexpr uint64_t maxMovieBox = 64ULL * 1024 * 1024;
					if (size - boxHeader > maxMovieBox)
						return std::nullopt;
					movie.resize(static_cast<size_t>(size - boxHeader));
					if (!readAt(file, static_cast<int64_t>(at + boxHeader), movie.data(),
							static_cast<int64_t>(movie.size())))
						return std::nullopt;
				}
				at += static_cast<int64_t>(size);
			}
			if (movie.empty())
				return std::nullopt;
			const View moov{movie.data(), movie.size()};
			std::optional<VideoStream> video;
			forEachBox(moov,
				[&](uint32_t type, const View& trak)
				{
					if (type == fourcc("trak") && !video)
					{
						VideoStream stream;
						if (readVideoTrack(trak, stream))
							video = stream;
					}
				});
			return video;
		}
	}

	std::optional<VideoStream> readVideoStream(const std::string& path)
	{
		const File file = openFile(path, "rb");
		if (!file)
			throw AudioFileError("can't open " + path + ": " + lastError());
		int64_t fileSize = 0;
		if (seekFile(file.get(), 0, SEEK_END))
			fileSize = tellFile(file.get());
		if (fileSize < 12)
			return std::nullopt;
		std::array<unsigned char, 12> magic{};
		if (!readAt(file.get(), 0, magic.data(), magic.size()))
			return std::nullopt;
		const auto is = [&magic](const char* id, size_t at) { return std::memcmp(magic.data() + at, id, 4) == 0; };
		try
		{
			if (is("RIFF", 0) && is("AVI ", 8))
				return AviParser(file.get(), false).parse(fileSize).video;
			// A MOV or MP4 file's first box says so at its type, after its size; an AAC stream starts differently.
			if (is("ftyp", 4) || is("moov", 4) || is("mdat", 4) || is("free", 4) || is("skip", 4) || is("wide", 4))
				return mp4VideoStream(file.get(), fileSize);
			return std::nullopt;
		}
		catch (const AudioFileError&)
		{
			return std::nullopt; // a damaged movie header reads as no video stream
		}
		catch (const ParseError&)
		{
			return std::nullopt;
		}
	}
}
