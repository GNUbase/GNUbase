// SPDX-License-Identifier: GPL-3.0-or-later
// Replacing the audio of a video file (#198, reference manual pp. 1536-1538). The video stream is copied without
// re-encoding: a new file type box, an mdat with only the video track's chunks and the new audio, and a movie box
// with the source's time scale, the video track's chunk offsets pointing into the new mdat and an audio track. The
// source's movie header duration is replaced by the video track's own duration, so a longer old audio track does not
// stretch the result. The new audio is an MP3 stream in an MP4 audio track, with an edit list that starts it at the
// video event's offset and trims the encoder's delay and padding; its two edit times are rounded to the movie's time
// scale, while the media time stays in the audio's sample rate.
#include "engine/audiofile/movieexport.h"

#include "engine/audiofile/audiofile.h"
#include "engine/audiofile/file.h"
#include "engine/audiofile/moviecontainer.h"
#include "platform/files.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <limits>
#include <stdexcept>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

namespace gnubase::engine::detail
{
	namespace
	{
		namespace fs = std::filesystem;

		uint32_t big32(const uint8_t* bytes)
		{
			return (static_cast<uint32_t>(bytes[0]) << 24U) | (static_cast<uint32_t>(bytes[1]) << 16U) |
				(static_cast<uint32_t>(bytes[2]) << 8U) | static_cast<uint32_t>(bytes[3]);
		}

		uint64_t big64(const uint8_t* bytes)
		{
			return (static_cast<uint64_t>(big32(bytes)) << 32U) | big32(bytes + 4);
		}

		void put32(uint8_t* bytes, uint32_t value)
		{
			bytes[0] = static_cast<uint8_t>(value >> 24U);
			bytes[1] = static_cast<uint8_t>(value >> 16U);
			bytes[2] = static_cast<uint8_t>(value >> 8U);
			bytes[3] = static_cast<uint8_t>(value);
		}

		void put64(uint8_t* bytes, uint64_t value)
		{
			put32(bytes, static_cast<uint32_t>(value >> 32U));
			put32(bytes + 4, static_cast<uint32_t>(value));
		}

		std::string fourccText(uint32_t type)
		{
			std::string text(4, ' ');
			for (int i = 0; i < 4; ++i)
				text[static_cast<size_t>(i)] =
					static_cast<char>((type >> (24U - (8U * static_cast<uint32_t>(i)))) & 0xffU);
			return text;
		}

		// A box in a buffer: the box header's start, its payload's start and its end (exclusive).
		struct InBox
		{
			uint32_t type = 0;
			size_t start = 0;
			size_t payload = 0;
			size_t end = 0;
		};

		std::vector<InBox> scanBoxes(const uint8_t* data, size_t begin, size_t end)
		{
			std::vector<InBox> boxes;
			size_t at = begin;
			while (at + 8 <= end)
			{
				uint64_t size = big32(data + at);
				const uint32_t type = big32(data + at + 4);
				size_t header = 8;
				if (size == 1)
				{
					if (at + 16 > end)
						throw ParseError("a box is cut off");
					size = big64(data + at + 8);
					header = 16;
				}
				else if (size == 0)
				{
					size = end - at;
				}
				if (size < header || size > end - at)
					throw ParseError("a box reaches beyond its parent");
				boxes.push_back({type, at, at + header, at + static_cast<size_t>(size)});
				at += static_cast<size_t>(size);
			}
			return boxes;
		}

		std::vector<InBox> childBoxes(const std::vector<uint8_t>& bytes, const InBox& box)
		{
			return scanBoxes(bytes.data(), box.payload, box.end);
		}

		const InBox* findBox(const std::vector<InBox>& boxes, uint32_t type)
		{
			for (const InBox& box : boxes)
				if (box.type == type)
					return &box;
			return nullptr;
		}

		const InBox& requireBox(const std::vector<InBox>& boxes, uint32_t type, const char* what)
		{
			if (const InBox* box = findBox(boxes, type))
				return *box;
			throw ParseError(std::string("no ") + what);
		}

		uint8_t payloadVersion(const std::vector<uint8_t>& bytes, const InBox& box)
		{
			if (box.payload >= box.end)
				throw ParseError("a header is cut off");
			return bytes[box.payload];
		}

		uint32_t readAt32(const std::vector<uint8_t>& bytes, size_t at, size_t end)
		{
			if (at > end || end - at < 4)
				throw ParseError("a header is cut off");
			return big32(bytes.data() + at);
		}

		uint64_t readAt64(const std::vector<uint8_t>& bytes, size_t at, size_t end)
		{
			if (at > end || end - at < 8)
				throw ParseError("a header is cut off");
			return big64(bytes.data() + at);
		}

		bool readFileAt(std::FILE* file, int64_t at, void* bytes, size_t size)
		{
			return seekFile(file, at, SEEK_SET) && std::fread(bytes, 1, size, file) == size;
		}

		int64_t sizeOf(std::FILE* file)
		{
			if (!seekFile(file, 0, SEEK_END))
				return -1;
			return tellFile(file);
		}

		// The fourcc of the first sample entry, as "avc1" and so on.
		uint32_t sampleEntryType(const uint8_t* data, const InBox& stsd)
		{
			if (stsd.payload + 16 > stsd.end)
				throw ParseError("the sample description (stsd box) is cut off");
			return big32(data + stsd.payload + 12);
		}

		// The movie box's time scale, and whether its times are 64-bit.
		struct MovieHeader
		{
			bool wide = false;
			uint32_t timeScale = 0;
		};

		MovieHeader readMovieHeader(const std::vector<uint8_t>& moov, const InBox& mvhd)
		{
			MovieHeader header;
			if (mvhd.payload + 20 > mvhd.end)
				throw ParseError("the movie header (mvhd box) is cut off");
			header.wide = payloadVersion(moov, mvhd) == 1;
			const size_t length = mvhd.end - mvhd.payload;
			if (header.wide)
			{
				if (length < 112)
					throw ParseError("the movie header (mvhd box) is cut off");
				header.timeScale = readAt32(moov, mvhd.payload + 20, mvhd.end);
			}
			else
			{
				if (length < 100)
					throw ParseError("the movie header (mvhd box) is cut off");
				header.timeScale = readAt32(moov, mvhd.payload + 12, mvhd.end);
			}
			if (header.timeScale == 0)
				throw ParseError("the movie's time scale is 0");
			return header;
		}

		uint32_t trackIdOf(const std::vector<uint8_t>& bytes, const InBox& tkhd)
		{
			const bool wide = payloadVersion(bytes, tkhd) == 1;
			return readAt32(bytes, tkhd.payload + (wide ? 20 : 12), tkhd.end);
		}

		// The track header's duration, in the movie's time scale; known is false when the header leaves it unset.
		uint64_t trackDurationOf(const std::vector<uint8_t>& bytes, const InBox& tkhd, bool& known)
		{
			const bool wide = payloadVersion(bytes, tkhd) == 1;
			const uint64_t duration =
				wide ? readAt64(bytes, tkhd.payload + 28, tkhd.end) : readAt32(bytes, tkhd.payload + 20, tkhd.end);
			const uint64_t unset = wide ? std::numeric_limits<uint64_t>::max() : std::numeric_limits<uint32_t>::max();
			known = duration != 0 && duration != unset;
			return duration;
		}

		double mediaDurationSeconds(const std::vector<uint8_t>& mdiaBytes, const InBox& mdia)
		{
			const std::vector<InBox> boxes = childBoxes(mdiaBytes, mdia);
			const InBox& mdhd = requireBox(boxes, fourcc("mdhd"), "media header (mdhd box)");
			const bool wide = payloadVersion(mdiaBytes, mdhd) == 1;
			const uint32_t scale = readAt32(mdiaBytes, mdhd.payload + (wide ? 20 : 12), mdhd.end);
			const uint64_t duration = wide ? readAt64(mdiaBytes, mdhd.payload + 24, mdhd.end)
										   : readAt32(mdiaBytes, mdhd.payload + 16, mdhd.end);
			if (scale == 0)
				throw ParseError("the video track's time scale is 0");
			return static_cast<double>(duration) / static_cast<double>(scale);
		}

		std::vector<InBox> trakBoxes(const std::vector<uint8_t>& trak)
		{
			const size_t header = trak.size() >= 4 && big32(trak.data()) == 1 ? 16 : 8;
			return scanBoxes(trak.data(), header, trak.size());
		}

		InBox sampleTableOf(const std::vector<uint8_t>& trak)
		{
			const InBox mdia = requireBox(trakBoxes(trak), fourcc("mdia"), "media box");
			const InBox minf = requireBox(childBoxes(trak, mdia), fourcc("minf"), "media information");
			return requireBox(childBoxes(trak, minf), fourcc("stbl"), "sample table");
		}

		struct VideoChunk
		{
			uint64_t offset = 0;
			uint64_t size = 0;
		};

		// The video track's chunks: where each starts in the source and how many bytes it holds, from the sample
		// tables of its stbl box.
		std::vector<VideoChunk> videoChunks(const std::vector<uint8_t>& trak, uint64_t sourceSize)
		{
			const InBox stbl = sampleTableOf(trak);
			const std::vector<InBox> sampleBoxes = childBoxes(trak, stbl);
			const InBox& stsz = requireBox(sampleBoxes, fourcc("stsz"), "sample size table (stsz box)");
			const InBox& stsc = requireBox(sampleBoxes, fourcc("stsc"), "sample-to-chunk table (stsc box)");
			const InBox* chunkTable = findBox(sampleBoxes, fourcc("stco"));
			bool wideChunks = false;
			if (chunkTable == nullptr)
			{
				chunkTable = findBox(sampleBoxes, fourcc("co64"));
				wideChunks = true;
			}
			if (chunkTable == nullptr)
				throw ParseError("no chunk offset table (stco box)");

			if (stsz.payload + 12 > stsz.end)
				throw ParseError("the sample size table (stsz box) is cut off");
			const uint32_t fixedSize = readAt32(trak, stsz.payload + 4, stsz.end);
			const uint32_t sampleCount = readAt32(trak, stsz.payload + 8, stsz.end);
			if (fixedSize == 0 && static_cast<uint64_t>(sampleCount) * 4 > stsz.end - (stsz.payload + 12))
				throw ParseError("the sample size table (stsz box) is cut off");
			const auto sampleSize = [&](uint32_t index)
			{
				return fixedSize != 0 ? fixedSize
									  : readAt32(trak, stsz.payload + 12 + (static_cast<size_t>(index) * 4), stsz.end);
			};

			if (stsc.payload + 8 > stsc.end)
				throw ParseError("the sample-to-chunk table (stsc box) is cut off");
			const uint32_t runCount = readAt32(trak, stsc.payload + 4, stsc.end);
			if (runCount == 0 || static_cast<uint64_t>(runCount) * 12 > stsc.end - (stsc.payload + 8))
				throw ParseError("the sample-to-chunk table (stsc box) is cut off");
			struct Run
			{
				uint32_t firstChunk = 0;
				uint32_t samples = 0;
			};
			std::vector<Run> runs;
			runs.reserve(runCount);
			for (uint32_t i = 0; i < runCount; ++i)
			{
				const size_t at = stsc.payload + 8 + (static_cast<size_t>(i) * 12);
				runs.push_back({readAt32(trak, at, stsc.end), readAt32(trak, at + 4, stsc.end)});
			}

			const InBox& chunks = *chunkTable;
			if (chunks.payload + 8 > chunks.end)
				throw ParseError("the chunk offset table is cut off");
			const uint32_t chunkCount = readAt32(trak, chunks.payload + 4, chunks.end);
			const size_t stride = wideChunks ? 8 : 4;
			if (static_cast<uint64_t>(chunkCount) * stride > chunks.end - (chunks.payload + 8))
				throw ParseError("the chunk offset table is cut off");
			if (chunkCount == 0)
				throw ParseError("the video track has no samples");
			std::vector<uint64_t> offsets;
			offsets.reserve(chunkCount);
			for (uint32_t i = 0; i < chunkCount; ++i)
			{
				const size_t at = chunks.payload + 8 + (static_cast<size_t>(i) * stride);
				offsets.push_back(wideChunks ? readAt64(trak, at, chunks.end) : readAt32(trak, at, chunks.end));
			}

			std::vector<VideoChunk> result;
			result.reserve(chunkCount);
			uint32_t sample = 0;
			size_t run = 0;
			for (uint32_t chunk = 1; chunk <= chunkCount; ++chunk)
			{
				while (run + 1 < runs.size() && runs[run + 1].firstChunk <= chunk)
					++run;
				if (runs[run].firstChunk > chunk)
					throw ParseError("the sample-to-chunk table doesn't cover the video's chunks");
				uint64_t size = 0;
				for (uint32_t i = 0; i < runs[run].samples; ++i)
				{
					if (sample >= sampleCount)
						throw ParseError("the video's sample tables disagree on the number of samples");
					const uint32_t each = sampleSize(sample);
					if (each > std::numeric_limits<uint64_t>::max() - size)
						throw ParseError("the video's samples are too large");
					size += each;
					++sample;
				}
				VideoChunk entry;
				entry.offset = offsets[chunk - 1];
				entry.size = size;
				if (entry.offset > sourceSize || entry.size > sourceSize - entry.offset)
					throw ParseError("the video's samples reach beyond the file");
				result.push_back(entry);
			}
			if (sample != sampleCount)
				throw ParseError("the video's sample tables disagree on the number of samples");
			return result;
		}

		// Removes the trak box's child box of the given type, such as its tref, and updates the trak box's size.
		void removeChildBox(std::vector<uint8_t>& box, uint32_t type)
		{
			const bool extended = box.size() >= 4 && big32(box.data()) == 1;
			const size_t header = extended ? 16 : 8;
			const std::vector<InBox> children = scanBoxes(box.data(), header, box.size());
			bool removed = false;
			for (auto it = children.rbegin(); it != children.rend(); ++it)
			{
				if (it->type != type)
					continue;
				box.erase(box.begin() + static_cast<std::ptrdiff_t>(it->start),
					box.begin() + static_cast<std::ptrdiff_t>(it->end));
				removed = true;
			}
			if (!removed)
				return;
			if (extended)
			{
				put64(box.data() + 8, static_cast<uint64_t>(box.size()));
			}
			else
			{
				if (box.size() > std::numeric_limits<uint32_t>::max())
					throw ParseError("a box is too large");
				put32(box.data(), static_cast<uint32_t>(box.size()));
			}
		}

		// Points a video track's chunk offset table at the chunks' new offsets in the output's mdat box.
		void rewriteChunkOffsets(std::vector<uint8_t>& trak, const std::vector<uint64_t>& offsets)
		{
			const InBox stbl = sampleTableOf(trak);
			const std::vector<InBox> sampleBoxes = childBoxes(trak, stbl);
			bool found = false;
			for (const InBox& box : sampleBoxes)
			{
				if (box.type != fourcc("stco") && box.type != fourcc("co64"))
					continue;
				found = true;
				const bool wide = box.type == fourcc("co64");
				if (box.payload + 8 > box.end)
					throw ParseError("the chunk offset table is cut off");
				const uint32_t count = readAt32(trak, box.payload + 4, box.end);
				const size_t stride = wide ? 8 : 4;
				if (static_cast<uint64_t>(count) * stride > box.end - (box.payload + 8))
					throw ParseError("the chunk offset table is cut off");
				if (static_cast<size_t>(count) != offsets.size())
					throw ParseError("the video's chunk offset table changed");
				for (uint32_t i = 0; i < count; ++i)
				{
					const size_t at = box.payload + 8 + (static_cast<size_t>(i) * stride);
					if (wide)
					{
						put64(trak.data() + at, offsets[i]);
					}
					else
					{
						if (offsets[i] > std::numeric_limits<uint32_t>::max())
							throw ParseError("the video's chunk offsets are too large");
						put32(trak.data() + at, static_cast<uint32_t>(offsets[i]));
					}
				}
			}
			if (!found)
				throw ParseError("no chunk offset table (stco box)");
		}

		class ByteWriter
		{
		public:
			void u8(uint32_t value) { bytes.push_back(static_cast<uint8_t>(value)); }

			void u16(uint32_t value)
			{
				u8(value >> 8U);
				u8(value);
			}

			void u32(uint32_t value)
			{
				u16(value >> 16U);
				u16(value);
			}

			void u64(uint64_t value)
			{
				u32(static_cast<uint32_t>(value >> 32U));
				u32(static_cast<uint32_t>(value));
			}

			void bytesOf(const uint8_t* data, size_t size) { bytes.insert(bytes.end(), data, data + size); }

			void text(const char* text)
			{
				for (int i = 0; i < 4; ++i)
					u8(static_cast<uint8_t>(text[i]));
			}

			size_t beginBox(const char* type)
			{
				const size_t at = bytes.size();
				u32(0);
				text(type);
				return at;
			}

			size_t beginFull(const char* type, uint32_t flags = 0)
			{
				const size_t at = beginBox(type);
				u32(flags);
				return at;
			}

			void endBox(size_t at)
			{
				const size_t size = bytes.size() - at;
				if (size > std::numeric_limits<uint32_t>::max())
					throw ParseError("a box is too large");
				put32(bytes.data() + at, static_cast<uint32_t>(size));
			}

			std::vector<uint8_t> bytes;
		};

		struct Mp3Frame
		{
			uint64_t offset = 0;
			uint32_t size = 0;
		};

		struct Mp3Stream
		{
			std::vector<Mp3Frame> frames; // the audio frames, without an Info or Xing tag frame
			int sampleRate = 0;
			int channels = 0;
			int samplesPerFrame = 0;
			uint64_t dataStart = 0;
			uint64_t dataSize = 0;
			uint32_t delay = 0; // the encoder's priming frames, from the LAME tag
			uint32_t padding = 0;
		};

		// The MP3 frames of an MP3 file: MPEG-1 or 2 Layer III, at the expected sample rate. The first frame may be an
		// Info or Xing tag frame, which is left out of the audio frames, and whose LAME tag gives the encoder's delay
		// and padding.
		Mp3Stream readMp3(const std::string& path, double expectedRate)
		{
			const File file = openFile(path, "rb");
			if (!file)
				throw AudioFileError(lastError());
			const int64_t total = sizeOf(file.get());
			if (total <= 0)
				throw AudioFileError("the MP3 audio is empty");
			auto end = static_cast<uint64_t>(total);
			uint64_t at = 0;
			std::array<uint8_t, 10> tag{};
			if (readFileAt(file.get(), 0, tag.data(), tag.size()) && std::memcmp(tag.data(), "ID3", 3) == 0)
			{
				const uint64_t size = (static_cast<uint64_t>(tag[6] & 0x7fU) << 21U) |
					(static_cast<uint64_t>(tag[7] & 0x7fU) << 14U) | (static_cast<uint64_t>(tag[8] & 0x7fU) << 7U) |
					static_cast<uint64_t>(tag[9] & 0x7fU);
				at = 10 + size + ((tag[5] & 0x10U) != 0 ? 10 : 0);
			}
			if (end >= 128)
			{
				std::array<uint8_t, 3> tail{};
				if (readFileAt(file.get(), static_cast<int64_t>(end - 128), tail.data(), tail.size()) &&
					std::memcmp(tail.data(), "TAG", 3) == 0)
					end -= 128;
			}
			if (at >= end)
				throw AudioFileError("not an MP3 stream");
			Mp3Stream stream;
			bool tagFrame = false;
			std::vector<Mp3Frame> all;
			while (at + 4 <= end)
			{
				std::array<uint8_t, 4> header{};
				if (!readFileAt(file.get(), static_cast<int64_t>(at), header.data(), header.size()))
					throw AudioFileError("the MP3 audio is cut off");
				if (header[0] != 0xffU || (header[1] & 0xe0U) != 0xe0U)
					throw AudioFileError("the MP3 audio has damaged data at byte " + std::to_string(at));
				const uint32_t version = (header[1] >> 3U) & 3U; // 3: MPEG-1, 2: MPEG-2, 0: MPEG-2.5
				if (version == 1 || ((header[1] >> 1U) & 3U) != 1)
					throw AudioFileError("the audio is not MPEG Layer III");
				const uint32_t bitrateIndex = (header[2] >> 4U) & 0xfU;
				const uint32_t rateIndex = (header[2] >> 2U) & 3U;
				const uint32_t padding = (header[2] >> 1U) & 1U;
				if (bitrateIndex == 0 || bitrateIndex == 15 || rateIndex == 3)
					throw AudioFileError("the MP3 audio has damaged data at byte " + std::to_string(at));
				constexpr std::array<int, 14> rates1{32, 40, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320};
				constexpr std::array<int, 14> rates2{8, 16, 24, 32, 40, 48, 56, 64, 80, 96, 112, 128, 144, 160};
				const int bitrate = (version == 3 ? rates1 : rates2)[bitrateIndex - 1] * 1000;
				constexpr std::array<int, 3> baseRates{44100, 48000, 32000};
				int divisor = 4;
				if (version == 3)
					divisor = 1;
				else if (version == 2)
					divisor = 2;
				const int rate = baseRates[rateIndex] / divisor;
				const int samplesPerFrame = version == 3 ? 1152 : 576;
				const auto frameSize =
					static_cast<uint32_t>((((version == 3 ? 144 : 72) * bitrate) / rate) + static_cast<int>(padding));
				if (frameSize <= 4 || at + frameSize > end)
					throw AudioFileError("the MP3 audio is cut off at byte " + std::to_string(at));
				const int channels = ((header[3] >> 6U) & 3U) == 3 ? 1 : 2;
				if (all.empty())
				{
					if (rate != static_cast<int>(std::llround(expectedRate)))
						throw AudioFileError("the audio is at " + std::to_string(rate) + " Hz, not at " +
							std::to_string(static_cast<int>(std::llround(expectedRate))) + " Hz");
					stream.sampleRate = rate;
					stream.channels = channels;
					stream.samplesPerFrame = samplesPerFrame;
					// An Info or Xing tag frame: LAME's first frame, which holds the encoder's delay and padding.
					std::vector<uint8_t> first(frameSize);
					if (!readFileAt(file.get(), static_cast<int64_t>(at), first.data(), first.size()))
						throw AudioFileError("the MP3 audio is cut off");
					const bool mono = channels == 1;
					size_t sideInfo = 4 + ((header[1] & 1U) == 0 ? 2 : 0);
					if (version == 3)
						sideInfo += mono ? 17 : 32;
					else
						sideInfo += mono ? 9 : 17;
					if (sideInfo + 8 <= first.size() &&
						(std::memcmp(first.data() + sideInfo, "Xing", 4) == 0 ||
							std::memcmp(first.data() + sideInfo, "Info", 4) == 0))
					{
						tagFrame = true;
						const uint32_t flags = big32(first.data() + sideInfo + 4);
						size_t tagAt = sideInfo + 8;
						if ((flags & 1U) != 0)
							tagAt += 4;
						if ((flags & 2U) != 0)
							tagAt += 4;
						if ((flags & 4U) != 0)
							tagAt += 100;
						if ((flags & 8U) != 0)
							tagAt += 4;
						if (tagAt + 24 <= first.size() && first[tagAt] != 0)
						{
							const uint32_t value = (static_cast<uint32_t>(first[tagAt + 21]) << 16U) |
								(static_cast<uint32_t>(first[tagAt + 22]) << 8U) | first[tagAt + 23];
							stream.delay = (value >> 12U) + 529U;
							const int32_t pad = static_cast<int32_t>(value & 0xfffU) - 529;
							stream.padding = static_cast<uint32_t>(std::max<int32_t>(pad, 0));
						}
					}
				}
				else if (rate != stream.sampleRate || channels != stream.channels)
				{
					throw AudioFileError("the MP3 audio changes its format");
				}
				all.push_back({at, frameSize});
				at += frameSize;
			}
			if (at != end)
				throw AudioFileError("the MP3 audio has trailing data");
			if (all.empty() || (tagFrame && all.size() == 1))
				throw AudioFileError("the MP3 audio has no frames");
			stream.frames.assign(all.begin() + (tagFrame ? 1 : 0), all.end());
			stream.dataStart = stream.frames.front().offset;
			stream.dataSize = end - stream.dataStart;
			return stream;
		}

		// The audio track's sample entry: an MPEG-1 Layer III track in the MP4 audio sample entry with an esds box.
		void writeAudioSampleEntry(ByteWriter& writer, int channels, int sampleRate)
		{
			const size_t entry = writer.beginBox("mp4a");
			for (int i = 0; i < 6; ++i)
				writer.u8(0);
			writer.u16(1); // data reference index
			for (int i = 0; i < 8; ++i)
				writer.u8(0);
			writer.u16(static_cast<uint32_t>(channels));
			writer.u16(16); // sample size
			writer.u16(0);
			writer.u16(0);
			writer.u32(static_cast<uint32_t>(sampleRate) << 16U);
			const size_t esds = writer.beginFull("esds");
			// The ES descriptor: ES id 2, the decoder config (MPEG-1 audio, object type 0x6b, 192 kb/s) and the SL
			// config descriptor.
			constexpr uint8_t descriptor[] = {0x03, 0x80, 0x80, 0x80, 0x1b, 0x00, 0x02, 0x00, 0x04, 0x80, 0x80, 0x80,
				0x0d, 0x6b, 0x15, 0x00, 0x00, 0x00, 0x00, 0x02, 0xee, 0x00, 0x00, 0x02, 0xee, 0x00, 0x06, 0x80, 0x80,
				0x80, 0x01, 0x02};
			writer.bytesOf(descriptor, sizeof(descriptor));
			writer.endBox(esds);
			writer.endBox(entry);
		}

		void writeAudioTrack(ByteWriter& writer, const Mp3Stream& audio, uint32_t trackId, uint32_t sampleRate,
			uint64_t mediaDuration, uint64_t emptyEdit, uint64_t audioEdit, uint32_t delay, uint64_t chunkOffset)
		{
			const uint64_t trackDuration = emptyEdit + audioEdit;
			const bool wideTimes = trackDuration > std::numeric_limits<uint32_t>::max();
			const bool wideEdit = emptyEdit > std::numeric_limits<uint32_t>::max() ||
				audioEdit > std::numeric_limits<uint32_t>::max() || delay > 0x7fffffffU;
			const bool wideMedia = mediaDuration > std::numeric_limits<uint32_t>::max();
			const size_t trak = writer.beginBox("trak");
			{
				const size_t tkhd = writer.beginFull("tkhd", wideTimes ? 0x01000003U : 3U); // enabled, in movie
				if (wideTimes)
				{
					writer.u64(0); // creation time
					writer.u64(0); // modification time
					writer.u32(trackId);
					writer.u32(0); // reserved
					writer.u64(trackDuration);
				}
				else
				{
					writer.u32(0); // creation time
					writer.u32(0); // modification time
					writer.u32(trackId);
					writer.u32(0); // reserved
					writer.u32(static_cast<uint32_t>(trackDuration));
				}
				writer.u32(0);
				writer.u32(0);      // reserved
				writer.u16(0);      // layer
				writer.u16(0);      // alternate group
				writer.u16(0x0100); // volume 1.0
				writer.u16(0);      // reserved
				writer.u32(0x00010000);
				writer.u32(0);
				writer.u32(0);
				writer.u32(0);
				writer.u32(0x00010000);
				writer.u32(0);
				writer.u32(0);
				writer.u32(0);
				writer.u32(0x40000000);
				writer.u32(0); // width
				writer.u32(0); // height
				writer.endBox(tkhd);
			}
			{
				const size_t edts = writer.beginBox("edts");
				const size_t elst = writer.beginFull("elst", wideEdit ? 0x01000000U : 0U);
				writer.u32(emptyEdit > 0 ? 2 : 1);
				if (emptyEdit > 0)
				{
					if (wideEdit)
					{
						writer.u64(emptyEdit);
						writer.u64(0xffffffffffffffffULL); // an empty edit: media time -1
					}
					else
					{
						writer.u32(static_cast<uint32_t>(emptyEdit));
						writer.u32(0xffffffffU); // an empty edit: media time -1
					}
					writer.u16(1);
					writer.u16(0);
				}
				if (wideEdit)
				{
					writer.u64(audioEdit);
					writer.u64(delay);
				}
				else
				{
					writer.u32(static_cast<uint32_t>(audioEdit));
					writer.u32(delay);
				}
				writer.u16(1);
				writer.u16(0);
				writer.endBox(elst);
				writer.endBox(edts);
			}
			{
				const size_t mdia = writer.beginBox("mdia");
				const size_t mdhd = writer.beginFull("mdhd", wideMedia ? 0x01000000U : 0U);
				if (wideMedia)
				{
					writer.u64(0);
					writer.u64(0);
					writer.u32(sampleRate);
					writer.u64(mediaDuration);
				}
				else
				{
					writer.u32(0);
					writer.u32(0);
					writer.u32(sampleRate);
					writer.u32(static_cast<uint32_t>(mediaDuration));
				}
				writer.u16(0x55c4); // language "und"
				writer.u16(0);
				writer.endBox(mdhd);
				const size_t hdlr = writer.beginFull("hdlr");
				writer.u32(0);
				writer.text("soun");
				for (int i = 0; i < 3; ++i)
					writer.u32(0);
				const char name[] = "SoundHandler";
				writer.bytesOf(reinterpret_cast<const uint8_t*>(name), sizeof(name));
				writer.endBox(hdlr);
				const size_t minf = writer.beginBox("minf");
				{
					const size_t smhd = writer.beginFull("smhd");
					writer.u16(0);
					writer.u16(0);
					writer.endBox(smhd);
					const size_t dinf = writer.beginBox("dinf");
					const size_t dref = writer.beginFull("dref");
					writer.u32(1);
					const size_t url = writer.beginFull("url ", 1);
					writer.endBox(url);
					writer.endBox(dref);
					writer.endBox(dinf);
				}
				{
					const size_t stbl = writer.beginBox("stbl");
					{
						const size_t stsd = writer.beginFull("stsd");
						writer.u32(1);
						writeAudioSampleEntry(writer, audio.channels, static_cast<int>(sampleRate));
						writer.endBox(stsd);
					}
					{
						const size_t stts = writer.beginFull("stts");
						writer.u32(1);
						writer.u32(static_cast<uint32_t>(audio.frames.size()));
						writer.u32(static_cast<uint32_t>(audio.samplesPerFrame));
						writer.endBox(stts);
					}
					{
						const size_t stsc = writer.beginFull("stsc");
						writer.u32(1);
						writer.u32(1);
						writer.u32(static_cast<uint32_t>(audio.frames.size()));
						writer.u32(1);
						writer.endBox(stsc);
					}
					{
						const size_t stsz = writer.beginFull("stsz");
						writer.u32(0);
						writer.u32(static_cast<uint32_t>(audio.frames.size()));
						for (const Mp3Frame& frame : audio.frames)
							writer.u32(frame.size);
						writer.endBox(stsz);
					}
					if (chunkOffset <= std::numeric_limits<uint32_t>::max())
					{
						const size_t stco = writer.beginFull("stco");
						writer.u32(1);
						writer.u32(static_cast<uint32_t>(chunkOffset));
						writer.endBox(stco);
					}
					else
					{
						const size_t co64 = writer.beginFull("co64");
						writer.u32(1);
						writer.u64(chunkOffset);
						writer.endBox(co64);
					}
					writer.endBox(stbl);
				}
				writer.endBox(minf);
				writer.endBox(mdia);
			}
			writer.endBox(trak);
		}

		void copyRange(
			std::FILE* source, std::FILE* target, uint64_t from, uint64_t length, std::vector<uint8_t>& buffer)
		{
			if (!seekFile(source, static_cast<int64_t>(from), SEEK_SET))
				throw AudioFileError("can't read the source video: " + lastError());
			while (length > 0)
			{
				const auto want = static_cast<size_t>(std::min<uint64_t>(length, buffer.size()));
				if (std::fread(buffer.data(), 1, want, source) != want)
					throw AudioFileError("the source video is cut off");
				if (std::fwrite(buffer.data(), 1, want, target) != want)
					throw AudioFileError("can't write the video file: " + lastError());
				length -= want;
			}
		}

		// Frames of audio in the movie's time scale, rounded to its nearest tick.
		uint64_t movieTicks(uint64_t frames, uint32_t sampleRate, uint32_t timeScale)
		{
			const uint64_t whole = (frames / sampleRate) * timeScale;
			const uint64_t remainder = frames % sampleRate;
			return whole + (((remainder * timeScale) + (sampleRate / 2)) / sampleRate);
		}

		void writeMdatHeader(ByteWriter& header, uint64_t boxSize, bool wide)
		{
			if (wide)
			{
				header.u32(1);
				header.text("mdat");
				header.u64(boxSize);
			}
			else
			{
				header.u32(static_cast<uint32_t>(boxSize));
				header.text("mdat");
			}
		}

		std::vector<uint8_t> fileTypeBox()
		{
			ByteWriter writer;
			const size_t box = writer.beginBox("ftyp");
			writer.text("isom");
			writer.u32(0);
			writer.text("isom");
			writer.text("mp42");
			writer.endBox(box);
			return writer.bytes;
		}
	}

	namespace
	{
		[[noreturn]] void fail(const MovieAudioReplacement& replacement, const std::string& why)
		{
			throw AudioFileError("can't replace the audio of " + replacement.source + ": " + why);
		}
	}

	int64_t replaceMovieAudio(const MovieAudioReplacement& replacement)
	{
		if (replacement.audioFrames <= 0)
			fail(replacement, "there is no audio");
		if (replacement.delaySeconds < 0.0)
			fail(replacement, "the audio starts before the video");
		const auto rate = static_cast<int>(std::llround(replacement.sampleRate));
		if (rate != 44100 && rate != 48000)
			fail(replacement, "video export supports sample rates of 44100 and 48000 Hz only");
		std::error_code error;
		if (fs::equivalent(fs::u8path(replacement.source), fs::u8path(replacement.target), error) && !error)
			fail(replacement,
				"the output file would be the source video file; choose another folder or add to the file name");
		error.clear();
		if (!replacement.overwrite && fs::exists(fs::u8path(replacement.target), error))
			fail(replacement, "the file " + replacement.target + " exists already");
		const File source = openFile(replacement.source, "rb");
		if (!source)
			fail(replacement, "can't open it: " + lastError());
		const int64_t sourceSize = sizeOf(source.get());
		if (sourceSize < 12)
			fail(replacement, "it is too small to be a video file");
		{
			std::array<uint8_t, 12> magic{};
			if (!readFileAt(source.get(), 0, magic.data(), magic.size()))
				fail(replacement, "can't read it: " + lastError());
			if (std::memcmp(magic.data(), "RIFF", 4) == 0 && std::memcmp(magic.data() + 8, "AVI ", 4) == 0)
				fail(replacement, "it is an AVI file; only MOV and MP4 video files can have their audio replaced");
		}

		// Where the source's movie box is; its other top-level boxes (mdat, ftyp, free) are not copied.
		uint64_t moovStart = 0;
		uint64_t moovSize = 0;
		size_t moovHeader = 0;
		{
			int64_t at = 0;
			while (at + 8 <= sourceSize)
			{
				std::array<uint8_t, 16> header{};
				if (!readFileAt(source.get(), at, header.data(), 8))
					fail(replacement, "can't read it: " + lastError());
				uint64_t size = big32(header.data());
				const uint32_t type = big32(header.data() + 4);
				size_t boxHeader = 8;
				if (size == 1)
				{
					if (!readFileAt(source.get(), at + 8, header.data(), 8))
						fail(replacement, "the file is cut off");
					size = big64(header.data());
					boxHeader = 16;
				}
				else if (size == 0)
				{
					size = static_cast<uint64_t>(sourceSize - at);
				}
				if (size < boxHeader || size > static_cast<uint64_t>(sourceSize - at))
					fail(replacement, "a box reaches beyond the end of the file");
				if (type == fourcc("moov"))
				{
					if (moovSize != 0)
						fail(replacement, "it has more than one movie box");
					if (size - boxHeader > (64ULL << 20U))
						fail(replacement, "its movie box is too large");
					moovStart = static_cast<uint64_t>(at);
					moovSize = size;
					moovHeader = boxHeader;
				}
				at += static_cast<int64_t>(size);
			}
			if (at != sourceSize)
				fail(replacement, "the file is cut off");
		}
		if (moovSize == 0)
			fail(replacement, "no movie box");
		std::vector<uint8_t> moov(static_cast<size_t>(moovSize - moovHeader));
		if (!readFileAt(source.get(), static_cast<int64_t>(moovStart + moovHeader), moov.data(), moov.size()))
			fail(replacement, "can't read its movie box");
		try
		{
			const std::vector<InBox> boxes = scanBoxes(moov.data(), 0, moov.size());
			const InBox& mvhd = requireBox(boxes, fourcc("mvhd"), "movie header (mvhd box)");
			const MovieHeader header = readMovieHeader(moov, mvhd);
			const uint32_t scale = header.timeScale;
			std::vector<uint8_t> videoTrack;
			bool foundVideo = false;
			uint32_t maxTrackId = 0;
			double videoSeconds = 0.0;
			uint64_t videoDurationMovie = 0;
			for (const InBox& box : boxes)
			{
				if (box.type != fourcc("trak"))
					continue;
				const std::vector<InBox> trackBoxes = childBoxes(moov, box);
				const InBox& tkhd = requireBox(trackBoxes, fourcc("tkhd"), "track header (tkhd box)");
				const uint32_t trackId = trackIdOf(moov, tkhd);
				maxTrackId = std::max(maxTrackId, trackId);
				const InBox& mdia = requireBox(trackBoxes, fourcc("mdia"), "media box");
				const std::vector<InBox> mediaBoxes = childBoxes(moov, mdia);
				const InBox& hdlr = requireBox(mediaBoxes, fourcc("hdlr"), "handler box");
				if (readAt32(moov, hdlr.payload + 8, hdlr.end) != fourcc("vide"))
					continue;
				if (foundVideo)
					continue;
				foundVideo = true;
				bool tkhdKnown = false;
				const uint64_t tkhdDuration = trackDurationOf(moov, tkhd, tkhdKnown);
				if (tkhdKnown)
				{
					videoDurationMovie = tkhdDuration;
					videoSeconds = static_cast<double>(videoDurationMovie) / static_cast<double>(scale);
				}
				else
				{
					videoSeconds = mediaDurationSeconds(moov, mdia);
					const double ticks = videoSeconds * static_cast<double>(scale);
					if (!(ticks >= 1.0) || ticks > static_cast<double>(std::numeric_limits<uint64_t>::max()) / 2.0)
						fail(replacement, "its video has no duration or is too long");
					videoDurationMovie = static_cast<uint64_t>(std::llround(ticks));
				}
				const InBox& minf = requireBox(mediaBoxes, fourcc("minf"), "media information");
				const std::vector<InBox> minfBoxes = childBoxes(moov, minf);
				const InBox& stbl = requireBox(minfBoxes, fourcc("stbl"), "sample table");
				const std::vector<InBox> sampleBoxes = childBoxes(moov, stbl);
				const InBox& stsd = requireBox(sampleBoxes, fourcc("stsd"), "sample description (stsd box)");
				const uint32_t codec = sampleEntryType(moov.data(), stsd);
				if (codec != fourcc("avc1") && codec != fourcc("avc3"))
					fail(replacement, "its video is " + fourccText(codec) + ", not H.264");
				videoTrack.assign(moov.begin() + static_cast<std::ptrdiff_t>(box.start),
					moov.begin() + static_cast<std::ptrdiff_t>(box.end));
			}
			if (!foundVideo)
				fail(replacement, "it has no video stream");
			if (!(videoSeconds > 0.0))
				fail(replacement, "its video has no duration");
			if (!header.wide && videoDurationMovie > std::numeric_limits<uint32_t>::max())
				fail(replacement, "its video is too long");
			if (maxTrackId == std::numeric_limits<uint32_t>::max())
				fail(replacement, "it has too many tracks");
			const uint32_t audioTrackId = maxTrackId + 1;

			const Mp3Stream audio = [&]
			{
				try
				{
					return readMp3(replacement.audio, replacement.sampleRate);
				}
				catch (const AudioFileError& problem)
				{
					fail(replacement, "its new audio: " + std::string(problem.what()));
				}
			}();
			const double availableSeconds = videoSeconds - replacement.delaySeconds;
			if (!(availableSeconds > 0.0))
				fail(replacement, "its video ends before the audio starts");
			const int64_t playable = std::min<int64_t>(replacement.audioFrames,
				static_cast<int64_t>(std::floor((availableSeconds * replacement.sampleRate) + 1e-6)));
			if (playable <= 0)
				fail(replacement, "there is no room for the audio in the video");
			if (audio.frames.size() > std::numeric_limits<uint32_t>::max())
				fail(replacement, "the audio is too long");
			const uint64_t rawFrames =
				static_cast<uint64_t>(audio.frames.size()) * static_cast<uint64_t>(audio.samplesPerFrame);
			if (static_cast<uint64_t>(playable) + audio.delay > rawFrames)
				fail(replacement, "the audio is longer than the MP3 data");
			const double delayTicks = replacement.delaySeconds * static_cast<double>(scale);
			if (!(delayTicks >= 0.0) || delayTicks > static_cast<double>(std::numeric_limits<uint64_t>::max()) / 2.0)
				fail(replacement, "the audio's timing is too long for the video file");
			const uint64_t emptyEdit =
				replacement.delaySeconds > 0.0 ? static_cast<uint64_t>(std::llround(delayTicks)) : 0;
			uint64_t audioEdit = movieTicks(static_cast<uint64_t>(playable), static_cast<uint32_t>(rate), scale);
			if (emptyEdit >= videoDurationMovie)
				fail(replacement, "its video ends before the audio starts");
			audioEdit = std::min(audioEdit, videoDurationMovie - emptyEdit);
			if (audioEdit == 0)
				fail(replacement, "there is no room for the audio in the video");

			// The video track copied from the source: its tref points to a track that isn't in the output, its chunks
			// move into the new mdat box and its chunk offsets with them.
			removeChildBox(videoTrack, fourcc("tref"));
			const std::vector<VideoChunk> chunks = videoChunks(videoTrack, static_cast<uint64_t>(sourceSize));
			uint64_t videoBytes = 0;
			for (const VideoChunk& chunk : chunks)
			{
				if (chunk.size > std::numeric_limits<uint64_t>::max() - videoBytes)
					fail(replacement, "its video is too large");
				videoBytes += chunk.size;
			}
			if (audio.dataSize > std::numeric_limits<uint64_t>::max() - videoBytes)
				fail(replacement, "the video file is too large");
			const uint64_t payloadBytes = videoBytes + audio.dataSize;
			if (payloadBytes > std::numeric_limits<uint64_t>::max() - 16)
				fail(replacement, "the video file is too large");
			const bool wideMdat = payloadBytes > std::numeric_limits<uint32_t>::max() - 8;
			const uint64_t mdatHeaderSize = wideMdat ? 16 : 8;
			const std::vector<uint8_t> ftyp = fileTypeBox();
			const uint64_t chunkBase = static_cast<uint64_t>(ftyp.size()) + mdatHeaderSize;
			std::vector<uint64_t> newOffsets;
			newOffsets.reserve(chunks.size());
			uint64_t offset = 0;
			for (const VideoChunk& chunk : chunks)
			{
				newOffsets.push_back(chunkBase + offset);
				offset += chunk.size;
			}
			const uint64_t audioChunkOffset = chunkBase + videoBytes;
			rewriteChunkOffsets(videoTrack, newOffsets);

			std::vector<uint8_t> movieHeader(moov.begin() + static_cast<std::ptrdiff_t>(mvhd.start),
				moov.begin() + static_cast<std::ptrdiff_t>(mvhd.end));
			{
				const auto payload = static_cast<size_t>(mvhd.payload - mvhd.start);
				if (header.wide)
					put64(movieHeader.data() + payload + 24, videoDurationMovie);
				else
					put32(movieHeader.data() + payload + 16, static_cast<uint32_t>(videoDurationMovie));
				put32(movieHeader.data() + payload + (header.wide ? 108 : 96), audioTrackId + 1);
			}

			ByteWriter movie;
			{
				const size_t moovBox = movie.beginBox("moov");
				movie.bytesOf(movieHeader.data(), movieHeader.size());
				movie.bytesOf(videoTrack.data(), videoTrack.size());
				writeAudioTrack(movie, audio, audioTrackId, static_cast<uint32_t>(rate), rawFrames, emptyEdit,
					audioEdit, audio.delay, audioChunkOffset);
				movie.endBox(moovBox);
			}

			const std::string tempPath = replacement.target + ".part";
			bool done = false;
			try
			{
				{
					File target = openFile(tempPath, "wb");
					if (!target)
						fail(replacement, "can't write " + tempPath + ": " + lastError());
					const auto write = [&](const uint8_t* data, size_t size)
					{
						if (std::fwrite(data, 1, size, target.get()) != size)
							fail(replacement, "can't write " + tempPath + ": " + lastError());
					};
					write(ftyp.data(), ftyp.size());
					ByteWriter mdatHeader;
					writeMdatHeader(mdatHeader, payloadBytes + (wideMdat ? 16 : 8), wideMdat);
					write(mdatHeader.bytes.data(), mdatHeader.bytes.size());
					std::vector<uint8_t> buffer(1U << 20U);
					for (size_t i = 0; i < chunks.size();)
					{
						const uint64_t from = chunks[i].offset;
						uint64_t length = chunks[i].size;
						size_t next = i + 1;
						while (next < chunks.size() && chunks[next].offset == from + length)
						{
							length += chunks[next].size;
							++next;
						}
						copyRange(source.get(), target.get(), from, length, buffer);
						i = next;
					}
					const File mp3 = openFile(replacement.audio, "rb");
					if (!mp3)
						fail(replacement, "can't read its new audio: " + lastError());
					copyRange(mp3.get(), target.get(), audio.dataStart, audio.dataSize, buffer);
					write(movie.bytes.data(), movie.bytes.size());
					if (!closeFile(target))
						fail(replacement, "can't write " + tempPath + ": " + lastError());
				}
				try
				{
					// So that a power loss after replacing the target doesn't leave it empty or cut off.
					files::flushToDisk(fs::u8path(tempPath));
				}
				catch (const std::system_error& problem)
				{
					fail(replacement, problem.what());
				}
				if (!replacement.overwrite && fs::exists(fs::u8path(replacement.target), error))
					fail(replacement, "the file " + replacement.target + " exists already");
				if (!replaceFile(tempPath, replacement.target))
					fail(replacement, "can't write " + replacement.target + ": " + lastError());
				done = true;
			}
			catch (...)
			{
				if (!done)
				{
					std::error_code ignored;
					fs::remove(fs::u8path(tempPath), ignored);
				}
				throw;
			}
			return playable;
		}
		catch (const ParseError& problem)
		{
			fail(replacement, problem.what());
		}
	}
}
