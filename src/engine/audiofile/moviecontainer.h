// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "engine/audiofile/audiofile.h"
#include "engine/audiofile/file.h"
#include "engine/audiofile/moviereader.h"
#include "engine/media/videostream.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>

// The container headers shared by the audio readers and the video header reader (#198, #479): MOV and MP4 boxes, and
// AVI chunks. Everything here runs off the audio thread.
namespace gnubase::engine::detail
{
	// Something the file's structure doesn't allow, in words for "can't read <path>: ...".
	class ParseError : public std::runtime_error
	{
	public:
		using std::runtime_error::runtime_error;
	};

	constexpr uint32_t fourcc(const char (&text)[5])
	{
		return (static_cast<uint32_t>(static_cast<uint8_t>(text[0])) << 24U) |
			(static_cast<uint32_t>(static_cast<uint8_t>(text[1])) << 16U) |
			(static_cast<uint32_t>(static_cast<uint8_t>(text[2])) << 8U) |
			static_cast<uint32_t>(static_cast<uint8_t>(text[3]));
	}

	// A bounds-checked window on bytes read from a file; a read beyond it is a damaged file.
	struct View
	{
		const uint8_t* data = nullptr;
		size_t size = 0;

		void need(uint64_t at, uint64_t length) const
		{
			if (at > size || length > size - at)
				throw ParseError("a table is cut off or damaged");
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

		View from(size_t at) const
		{
			need(at, 0);
			return {data + at, size - at};
		}
	};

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
				throw ParseError("a box reaches beyond its parent");
			visit(type, parent.sub(at + header, size - header));
			at += static_cast<size_t>(size);
		}
	}

	inline std::optional<View> findBox(const View& parent, uint32_t type)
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

	inline View requireBox(const View& parent, uint32_t type, const char* what)
	{
		if (const std::optional<View> found = findBox(parent, type))
			return *found;
		throw ParseError(std::string("no ") + what);
	}

	inline uint32_t little(const uint8_t* bytes, int count)
	{
		uint32_t value = 0;
		for (int i = 0; i < count; ++i)
			value |= static_cast<uint32_t>(bytes[i]) << (8U * static_cast<uint32_t>(i));
		return value;
	}

	// An AVI file's header lists (hdrl) and, for the audio, its movie lists (movi): the first audio and video streams'
	// headers, and the audio's data chunks.
	struct AviStreams
	{
		MovieAudio audio;
		std::optional<VideoStream> video;
	};

	// An AVI file: RIFF chunks of an ID, a size and the content, in lists. The header list (hdrl) has a list (strl)
	// for each stream, with its kind (strh) and format (strf); the movie lists (movi) have the streams' data in
	// chunks named after the stream's number, such as 01wb for the second stream's audio. A file of more than 1 GB
	// has further RIFF lists (AVIX) with movie lists after the first. Without audio, the walk skips the movie lists
	// whole, as a video header needs only the header lists.
	class AviParser
	{
	public:
		explicit AviParser(std::FILE* file, bool audio = true) : m_file(file), m_audio(audio) {}

		AviStreams parse(int64_t fileSize)
		{
			chunks(0, fileSize, 0);
			return {std::move(m_movieAudio), std::move(m_video)};
		}

	private:
		bool readAt(int64_t at, uint8_t* bytes, size_t size)
		{
			return seekFile(m_file, at, SEEK_SET) && std::fread(bytes, 1, size, m_file) == size;
		}

		void chunks(int64_t at, int64_t end, int depth)
		{
			std::array<uint8_t, 12> header{};
			while (at + 8 <= end && readAt(at, header.data(), 8))
			{
				const auto is = [&header](const char* id, size_t from = 0)
				{ return std::memcmp(header.data() + from, id, 4) == 0; };
				const int64_t content = at + 8;
				// A recording that was cut off: what there is of it.
				const int64_t size = std::min<int64_t>(little(header.data() + 4, 4), end - content);
				if ((is("RIFF") || is("LIST")) && size >= 4 && depth < 5)
				{
					if (!readAt(content, header.data() + 8, 4))
						return;
					if (is("strl", 8))
						++m_streams;
					if (!is("INFO", 8) && !(!m_audio && is("movi", 8)))
						chunks(content + 4, content + size, depth + 1);
				}
				else if (is("strh") && size >= 4)
				{
					std::array<uint8_t, 36> streamHeader{};
					const size_t bytes = static_cast<size_t>(std::min<int64_t>(size, streamHeader.size()));
					if (readAt(content, streamHeader.data(), bytes))
					{
						if (std::memcmp(streamHeader.data(), "auds", 4) == 0)
						{
							if (m_audio && m_stream < 0)
								m_stream = m_streams;
						}
						else if (std::memcmp(streamHeader.data(), "vids", 4) == 0 && bytes >= 36 && m_videoStream < 0)
						{
							m_videoStream = m_streams;
							m_videoScale = little(streamHeader.data() + 20, 4);
							m_videoRate = little(streamHeader.data() + 24, 4);
							m_videoLength = little(streamHeader.data() + 32, 4);
						}
					}
				}
				else if (is("strf"))
				{
					if (m_audio && m_stream >= 0 && m_stream == m_streams)
					{
						format(content, size);
					}
					else if (m_videoStream >= 0 && m_videoStream == m_streams && size >= 12)
					{
						std::array<uint8_t, 12> bytes{};
						if (readAt(content, bytes.data(), bytes.size()))
						{
							VideoStream stream;
							stream.width = static_cast<int>(little(bytes.data() + 4, 4));
							stream.height = static_cast<int>(little(bytes.data() + 8, 4));
							if (m_videoScale != 0 && m_videoRate != 0 && m_videoLength != 0 && stream.width > 0 &&
								stream.height > 0)
							{
								stream.frames = m_videoLength;
								stream.framesPerSecond = static_cast<double>(m_videoRate) / m_videoScale;
								m_video = stream;
							}
						}
					}
				}
				else if (m_audio && m_stream >= 0 && header[0] == '0' + (m_stream / 10) &&
					header[1] == '0' + (m_stream % 10) && header[2] == 'w' && header[3] == 'b' && size > 0)
				{
					m_movieAudio.pieces.push_back({static_cast<uint64_t>(content), static_cast<uint64_t>(size)});
				}
				at = content + size + (size % 2);
			}
		}

		// A WAVEFORMATEX, or with the tag 0xfffe a WAVEFORMATEXTENSIBLE.
		void format(int64_t at, int64_t size)
		{
			std::array<uint8_t, 40> bytes{};
			if (size < 16 || !readAt(at, bytes.data(), static_cast<size_t>(std::min<int64_t>(size, 40))))
				throw AudioFileError("the audio format is cut off");
			uint32_t tag = little(bytes.data(), 2);
			if (tag == 0xfffe && size >= 40)
			{
				m_movieAudio.channelMask = little(bytes.data() + 20, 4);
				tag = little(bytes.data() + 24, 2);
			}
			if (tag != 1 && tag != 3 && tag != 0x55)
				throw AudioFileError("its audio (format " + std::to_string(tag) + ") is neither PCM nor MP3");
			m_movieAudio.mp3 = tag == 0x55;
			m_movieAudio.floating = tag == 3;
			m_movieAudio.channels = static_cast<int>(little(bytes.data() + 2, 2));
			m_movieAudio.sampleRate = little(bytes.data() + 4, 4);
			m_movieAudio.bits = static_cast<int>(little(bytes.data() + 14, 2));
			m_movieAudio.isUnsigned = m_movieAudio.bits == 8;
		}

		std::FILE* m_file;
		bool m_audio = true;    // read the audio stream's format and blocks
		int m_streams = -1;     // the number of the stream whose list is read
		int m_stream = -1;      // the first audio stream
		int m_videoStream = -1; // the first video stream
		uint32_t m_videoScale = 0;
		uint32_t m_videoRate = 0;
		uint32_t m_videoLength = 0;
		MovieAudio m_movieAudio;
		std::optional<VideoStream> m_video;
	};
}
