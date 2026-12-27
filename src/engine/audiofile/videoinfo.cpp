// SPDX-License-Identifier: GPL-3.0-or-later
// The video stream of a movie file (#198): readVideoStream reads the first video stream's header of a MOV, MP4 or AVI
// file, enough to know the size of its pictures, how many frames it has and the true rate they go by in real time.
// Decoding the pictures themselves needs a codec library GNUbase doesn't have yet. Everything here runs on the
// command thread or a job's thread, never on an audio thread.
#include "engine/audiofile/videoinfo.h"

#include "engine/audiofile/audiofile.h"
#include "engine/audiofile/file.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace gnubase::engine::detail
{
	namespace
	{
		// A bounds-checked window on bytes read from a file; a read beyond it is a damaged file.
		struct View
		{
			const uint8_t* data = nullptr;
			size_t size = 0;

			void need(uint64_t at, uint64_t length) const
			{
				if (at > size || length > size - at)
					throw AudioFileError("a table is cut off or damaged");
			}

			uint32_t u8(size_t at) const
			{
				need(at, 1);
				return data[at];
			}

			uint32_t u16(size_t at) const { return (u8(at) << 8U) | u8(at + 1); }

			uint32_t u32(size_t at) const { return (u16(at) << 16U) | u16(at + 2); }

			uint64_t u64(size_t at) const { return (static_cast<uint64_t>(u32(at)) << 32U) | u32(at + 4); }

			View sub(uint64_t at, uint64_t length) const
			{
				need(at, length);
				return {data + at, static_cast<size_t>(length)};
			}
		};

		constexpr uint32_t fourcc(const char* id)
		{
			return static_cast<uint32_t>(static_cast<uint8_t>(id[0])) << 24U |
				static_cast<uint32_t>(static_cast<uint8_t>(id[1])) << 16U |
				static_cast<uint32_t>(static_cast<uint8_t>(id[2])) << 8U |
				static_cast<uint32_t>(static_cast<uint8_t>(id[3]));
		}

		// Calls visit(type, payload) for each box of a box's payload.
		template <typename Visit> void forEachBox(const View& parent, Visit&& visit)
		{
			size_t at = 0;
			while (at + 8 <= parent.size)
			{
				uint64_t size = parent.u32(at);
				const uint32_t type = parent.u32(at + 4);
				size_t header = 8;
				if (size == 1)
				{
					size = parent.u64(at + 8);
					header = 16;
				}
				else if (size == 0)
				{
					size = parent.size - at;
				}
				if (size < header || size > parent.size - at)
					throw AudioFileError("a box reaches beyond its parent");
				visit(type, parent.sub(at + header, size - header));
				at += static_cast<size_t>(size);
			}
		}

		std::optional<View> findBox(const View& parent, uint32_t type)
		{
			std::optional<View> found;
			forEachBox(parent,
				[&found, type](uint32_t boxType, const View& payload)
				{
					if (boxType == type && !found)
						found = payload;
				});
			return found;
		}

		uint32_t little(const uint8_t* bytes, int count)
		{
			uint32_t value = 0;
			for (int i = 0; i < count; ++i)
				value |= static_cast<uint32_t>(bytes[i]) << (8U * static_cast<uint32_t>(i));
			return value;
		}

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

		// The first video stream of a MOV or MP4 file's movie box: its track's tkhd (picture size), mdhd (time scale
		// and duration) and stts (frame durations, whose first gives the rate). False if the box has no video track.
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
			const uint32_t firstDuration = times->u32(12);
			if (firstDuration == 0)
				return false;
			video.framesPerSecond = static_cast<double>(scale) / static_cast<double>(firstDuration);
			int64_t frames = 0;
			for (uint32_t i = 0; i < entries && 8 + (i * 8ULL) + 8 <= times->size; ++i)
				frames += times->u32(8 + (i * 8ULL));
			video.frames = frames;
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

		// An AVI file's header lists (hdrl): the first stream list (strl) whose kind (strh) is "vids" gives its rate
		// (dwRate/dwScale), frame count (dwLength) and, in its format (strf, a BITMAPINFOHEADER), the picture size.
		std::optional<VideoStream> aviVideoStream(std::FILE* file, int64_t fileSize)
		{
			std::optional<VideoStream> video;
			int streams = 0; // the stream list being read
			int videoStream = -1;
			uint32_t scale = 0;
			uint32_t rate = 0;
			uint32_t length = 0;
			std::function<void(int64_t, int64_t, int)> chunks;
			chunks = [&](int64_t at, int64_t end, int depth)
			{
				std::array<uint8_t, 12> header{};
				while (at + 8 <= end && readAt(file, at, header.data(), 8))
				{
					const auto is = [&header](const char* id, size_t from = 0)
					{ return std::memcmp(header.data() + from, id, 4) == 0; };
					const int64_t content = at + 8;
					const int64_t size = std::min<int64_t>(little(header.data() + 4, 4), end - content);
					if ((is("RIFF") || is("LIST")) && size >= 4 && depth < 5)
					{
						if (!readAt(file, content, header.data() + 8, 4))
							return;
						if (is("strl", 8))
							++streams;
						if (!is("INFO", 8))
							chunks(content + 4, content + size, depth + 1);
					}
					else if (is("strh") && size >= 36 && videoStream < 0)
					{
						std::array<uint8_t, 36> streamHeader{};
						if (readAt(file, content, streamHeader.data(), streamHeader.size()) &&
							std::memcmp(streamHeader.data(), "vids", 4) == 0)
						{
							videoStream = streams;
							scale = little(streamHeader.data() + 20, 4);
							rate = little(streamHeader.data() + 24, 4);
							length = little(streamHeader.data() + 32, 4);
						}
					}
					else if (is("strf") && streams == videoStream && size >= 12)
					{
						std::array<uint8_t, 12> format{};
						if (readAt(file, content, format.data(), format.size()))
						{
							VideoStream stream;
							stream.width = static_cast<int>(little(format.data() + 4, 4));
							stream.height = static_cast<int>(little(format.data() + 8, 4));
							if (scale != 0 && rate != 0 && length != 0 && stream.width > 0 && stream.height > 0)
							{
								stream.frames = length;
								stream.framesPerSecond = static_cast<double>(rate) / static_cast<double>(scale);
								video = stream;
							}
						}
					}
					at = content + size + (size % 2);
				}
			};
			chunks(0, fileSize, 0);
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
				return aviVideoStream(file.get(), fileSize);
			// A MOV or MP4 file's first box says so at its type, after its size; an AAC stream starts differently.
			if (is("ftyp", 4) || is("moov", 4) || is("mdat", 4) || is("free", 4) || is("skip", 4) || is("wide", 4))
				return mp4VideoStream(file.get(), fileSize);
			return std::nullopt;
		}
		catch (const AudioFileError&)
		{
			return std::nullopt; // a damaged movie header reads as no video stream
		}
	}
}
