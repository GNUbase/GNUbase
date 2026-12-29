// SPDX-License-Identifier: GPL-3.0-or-later
// Replacing the audio of a video file (#198, reference manual pp. 1536-1538). The video stream is copied without
// re-encoding: its movie track box is kept as it is, with only its chunk offsets moved if a file type box has to be
// put in front of the source, and its movie durations scaled to a movie time scale that also holds the audio's sample
// rate (so that the audio's edit list is exact). The new audio is an MP3 stream in an MP4 audio track, with an edit
// list that starts it at the video event's offset and trims the encoder's delay and padding.
#include "engine/audiofile/movieexport.h"

#include "engine/audiofile/audiofile.h"
#include "engine/audiofile/file.h"
#include "engine/audiofile/moviecontainer.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <limits>
#include <numeric>
#include <stdexcept>
#include <string>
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

		struct Patch
		{
			uint64_t offset = 0;
			std::array<uint8_t, 4> bytes{};
			size_t size = 0;
		};

		struct TopBox
		{
			uint32_t type = 0;
			uint64_t start = 0;
			uint64_t size = 0;
			size_t header = 0;
		};

		// The fourcc of the first sample entry, as "avc1" and so on.
		uint32_t sampleEntryType(const uint8_t* data, const InBox& stsd)
		{
			if (stsd.payload + 16 > stsd.end)
				throw ParseError("the sample description (stsd box) is cut off");
			return big32(data + stsd.payload + 12);
		}

		// The movie box's time scale, duration and next track id (mvhd), with the offsets of what a new movie changes.
		struct MovieHeader
		{
			bool wide = false;
			size_t length = 0;
			uint32_t timeScale = 0;
			uint64_t duration = 0;
			uint32_t nextTrack = 0;
		};

		MovieHeader readMovieHeader(const std::vector<uint8_t>& moov, const InBox& mvhd)
		{
			MovieHeader header;
			if (mvhd.payload + 20 > mvhd.end)
				throw ParseError("the movie header (mvhd box) is cut off");
			header.wide = payloadVersion(moov, mvhd) == 1;
			header.length = mvhd.end - mvhd.payload;
			if (header.wide)
			{
				if (header.length < 112)
					throw ParseError("the movie header (mvhd box) is cut off");
				header.timeScale = readAt32(moov, mvhd.payload + 20, mvhd.end);
				header.duration = readAt64(moov, mvhd.payload + 24, mvhd.end);
				header.nextTrack = readAt32(moov, mvhd.payload + 108, mvhd.end);
			}
			else
			{
				if (header.length < 100)
					throw ParseError("the movie header (mvhd box) is cut off");
				header.timeScale = readAt32(moov, mvhd.payload + 12, mvhd.end);
				header.duration = readAt32(moov, mvhd.payload + 16, mvhd.end);
				header.nextTrack = readAt32(moov, mvhd.payload + 96, mvhd.end);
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

		// Scales the movie times of a track copied from the source: its header's duration and its edit list's segment
		// durations. Media times are in the media's own time scale and stay as they are.
		void scaleMovieTimes(std::vector<uint8_t>& trak, uint64_t factor)
		{
			if (factor == 1)
				return;
			const std::vector<InBox> boxes = scanBoxes(trak.data(), big32(trak.data()) == 1 ? 16 : 8, trak.size());
			const InBox& header = requireBox(boxes, fourcc("tkhd"), "track header (tkhd box)");
			const bool wide = payloadVersion(trak, header) == 1;
			if (wide)
			{
				const uint64_t old = readAt64(trak, header.payload + 28, header.end);
				if (old != 0 && old != std::numeric_limits<uint64_t>::max())
				{
					if (old > std::numeric_limits<uint64_t>::max() / factor)
						throw ParseError("the video's duration is too large");
					put64(trak.data() + header.payload + 28, old * factor);
				}
			}
			else
			{
				const uint32_t old = readAt32(trak, header.payload + 20, header.end);
				if (old != 0 && old != std::numeric_limits<uint32_t>::max())
				{
					if (old > std::numeric_limits<uint32_t>::max() / factor)
						throw ParseError("the video's duration is too large");
					put32(trak.data() + header.payload + 20, static_cast<uint32_t>(old * factor));
				}
			}
			for (const InBox& edts : boxes)
			{
				if (edts.type != fourcc("edts"))
					continue;
				const std::vector<InBox> editBoxes = scanBoxes(trak.data(), edts.payload, edts.end);
				const InBox* edits = findBox(editBoxes, fourcc("elst"));
				if (edits == nullptr)
					continue;
				const bool editWide = payloadVersion(trak, *edits) == 1;
				const uint32_t count = readAt32(trak, edits->payload + 4, edits->end);
				const size_t stride = editWide ? 20 : 12;
				for (uint32_t i = 0; i < count; ++i)
				{
					const size_t at = edits->payload + 8 + (static_cast<size_t>(i) * stride);
					if (editWide)
					{
						const uint64_t old = readAt64(trak, at, edits->end);
						if (old != 0 && old != std::numeric_limits<uint64_t>::max())
						{
							if (old > std::numeric_limits<uint64_t>::max() / factor)
								throw ParseError("the video's edit is too long");
							put64(trak.data() + at, old * factor);
						}
					}
					else
					{
						const uint32_t old = readAt32(trak, at, edits->end);
						if (old != 0 && old != std::numeric_limits<uint32_t>::max())
						{
							if (old > std::numeric_limits<uint32_t>::max() / factor)
								throw ParseError("the video's edit is too long");
							put32(trak.data() + at, static_cast<uint32_t>(old * factor));
						}
					}
				}
			}
		}

		// Moves a track's chunk offsets by delta, for a file type box written in front of the source.
		void shiftChunkOffsets(std::vector<uint8_t>& trak, uint64_t delta)
		{
			if (delta == 0)
				return;
			const std::vector<InBox> boxes = scanBoxes(trak.data(), big32(trak.data()) == 1 ? 16 : 8, trak.size());
			const InBox& mdia = requireBox(boxes, fourcc("mdia"), "media box");
			const std::vector<InBox> mediaBoxes = scanBoxes(trak.data(), mdia.payload, mdia.end);
			const InBox& minf = requireBox(mediaBoxes, fourcc("minf"), "media information");
			const std::vector<InBox> minfBoxes = scanBoxes(trak.data(), minf.payload, minf.end);
			const InBox& stbl = requireBox(minfBoxes, fourcc("stbl"), "sample table");
			const std::vector<InBox> sampleBoxes = scanBoxes(trak.data(), stbl.payload, stbl.end);
			for (const InBox& box : sampleBoxes)
			{
				if (box.type == fourcc("stco"))
				{
					const uint32_t count = readAt32(trak, box.payload + 4, box.end);
					for (uint32_t i = 0; i < count; ++i)
					{
						const size_t at = box.payload + 8 + (static_cast<size_t>(i) * 4);
						const uint64_t old = readAt32(trak, at, box.end);
						if (old + delta > std::numeric_limits<uint32_t>::max())
							throw ParseError("the video's chunk offsets are too large");
						put32(trak.data() + at, static_cast<uint32_t>(old + delta));
					}
				}
				else if (box.type == fourcc("co64"))
				{
					const uint32_t count = readAt32(trak, box.payload + 4, box.end);
					for (uint32_t i = 0; i < count; ++i)
					{
						const size_t at = box.payload + 8 + (static_cast<size_t>(i) * 8);
						const uint64_t old = readAt64(trak, at, box.end);
						if (old > std::numeric_limits<uint64_t>::max() - delta)
							throw ParseError("the video's chunk offsets are too large");
						put64(trak.data() + at, old + delta);
					}
				}
			}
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
			uint32_t mediaDuration, uint32_t emptyEdit, uint32_t audioEdit, uint32_t delay, uint64_t chunkOffset)
		{
			const uint32_t trackDuration = emptyEdit + audioEdit;
			const size_t trak = writer.beginBox("trak");
			{
				const size_t tkhd = writer.beginFull("tkhd", 3); // enabled, in movie
				writer.u32(0);                                   // creation time
				writer.u32(0);                                   // modification time
				writer.u32(trackId);
				writer.u32(0); // reserved
				writer.u32(trackDuration);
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
				const size_t elst = writer.beginFull("elst");
				writer.u32(emptyEdit > 0 ? 2 : 1);
				if (emptyEdit > 0)
				{
					writer.u32(emptyEdit);
					writer.u32(0xffffffffU); // an empty edit: media time -1
					writer.u16(1);
					writer.u16(0);
				}
				writer.u32(audioEdit);
				writer.u32(delay);
				writer.u16(1);
				writer.u16(0);
				writer.endBox(elst);
				writer.endBox(edts);
			}
			{
				const size_t mdia = writer.beginBox("mdia");
				const size_t mdhd = writer.beginFull("mdhd");
				writer.u32(0);
				writer.u32(0);
				writer.u32(sampleRate);
				writer.u32(mediaDuration);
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

		void copyRange(std::FILE* source, std::FILE* target, uint64_t from, uint64_t length)
		{
			if (!seekFile(source, static_cast<int64_t>(from), SEEK_SET))
				throw AudioFileError("can't read the source video: " + lastError());
			std::vector<uint8_t> buffer(1U << 20U);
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
		if (fs::u8path(replacement.source) == fs::u8path(replacement.target))
			fail(replacement,
				"the output file would be the source video file; choose another folder or add to the file name");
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

		// The top-level boxes of the source: where its movie box is, whether a file type box comes first, and which
		// boxes have a size of 0 (then the output patches their sizes in place).
		std::vector<TopBox> tops;
		std::vector<Patch> patches;
		bool hasFtyp = false;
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
					if (size > std::numeric_limits<uint32_t>::max())
						fail(replacement, "a box without a size is larger than 4 GB");
					Patch patch;
					patch.offset = static_cast<uint64_t>(at);
					patch.size = 4;
					put32(patch.bytes.data(), static_cast<uint32_t>(size));
					patches.push_back(patch);
				}
				if (size < boxHeader || size > static_cast<uint64_t>(sourceSize - at))
					fail(replacement, "a box reaches beyond the end of the file");
				if (tops.empty() && type == fourcc("ftyp"))
				{
					if (size < 12)
						fail(replacement, "its file type box is damaged");
					hasFtyp = true;
				}
				if (type == fourcc("moov"))
				{
					if (moovSize != 0)
						fail(replacement, "it has more than one movie box");
					if (size == 0 || size - boxHeader > (64ULL << 20U))
						fail(replacement, "its movie box is too large");
					moovStart = static_cast<uint64_t>(at);
					moovSize = size;
					moovHeader = boxHeader;
				}
				tops.push_back({type, static_cast<uint64_t>(at), size, boxHeader});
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
			std::vector<uint8_t> videoTrack;
			uint32_t maxTrackId = 0;
			double videoSeconds = header.duration > 0
				? static_cast<double>(header.duration) / static_cast<double>(header.timeScale)
				: 0.0;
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
				if (!videoTrack.empty())
					continue;
				if (videoSeconds <= 0.0)
					videoSeconds = mediaDurationSeconds(moov, mdia);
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
			if (videoTrack.empty())
				fail(replacement, "it has no video stream");
			if (!(videoSeconds > 0.0))
				fail(replacement, "its video has no duration");

			// A movie time scale divisible by the audio's sample rate makes the audio's edit list exact.
			const uint64_t scale = static_cast<uint64_t>(header.timeScale) /
				std::gcd<uint64_t>(header.timeScale, static_cast<uint64_t>(rate)) * static_cast<uint64_t>(rate);
			if (scale > std::numeric_limits<uint32_t>::max())
				fail(replacement, "its movie time scale is too large");
			const uint64_t factor = scale / header.timeScale;
			const uint64_t oldDuration = header.duration > 0
				? header.duration
				: static_cast<uint64_t>(std::llround(videoSeconds * header.timeScale));
			if (oldDuration > std::numeric_limits<uint64_t>::max() / std::max<uint64_t>(factor, 1))
				fail(replacement, "its duration is too large");
			const uint64_t movieDuration = oldDuration * factor;
			if (!header.wide && movieDuration > std::numeric_limits<uint32_t>::max())
				fail(replacement, "its duration is too large");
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
			const uint64_t rawFrames =
				static_cast<uint64_t>(audio.frames.size()) * static_cast<uint64_t>(audio.samplesPerFrame);
			if (static_cast<uint64_t>(playable) + audio.delay > rawFrames)
				fail(replacement, "the audio is longer than the MP3 data");
			if (rawFrames > std::numeric_limits<uint32_t>::max())
				fail(replacement, "the audio is too long");
			const uint64_t scalePerFrame = scale / static_cast<uint64_t>(rate);
			const uint64_t audioEdit = static_cast<uint64_t>(playable) * scalePerFrame;
			const uint64_t emptyEdit = replacement.delaySeconds > 0.0
				? static_cast<uint64_t>(std::llround(replacement.delaySeconds * static_cast<double>(scale)))
				: 0;
			if (emptyEdit > std::numeric_limits<uint32_t>::max() || audioEdit > std::numeric_limits<uint32_t>::max() ||
				emptyEdit + audioEdit > std::numeric_limits<uint32_t>::max())
				fail(replacement, "the audio's timing is too long for the video file");
			if (audio.delay > static_cast<uint64_t>(std::numeric_limits<int32_t>::max()))
				fail(replacement, "the MP3 encoder's delay is too large");

			// The video track copied from the source, its movie times in the new scale and its chunk offsets moved if a
			// file type box goes in front.
			const std::vector<uint8_t> ftyp = hasFtyp ? std::vector<uint8_t>() : fileTypeBox();
			shiftChunkOffsets(videoTrack, ftyp.size());
			scaleMovieTimes(videoTrack, factor);

			// The output: the source with its movie box turned into free space (and its file type box made MP4's, and
			// a size-less box given its size), then a movie data box with the audio, then the new movie box.
			std::vector<uint8_t> movieHeader(moov.begin() + static_cast<std::ptrdiff_t>(mvhd.start),
				moov.begin() + static_cast<std::ptrdiff_t>(mvhd.end));
			{
				const auto payload = static_cast<size_t>(mvhd.payload - mvhd.start);
				put32(movieHeader.data() + payload + (header.wide ? 20 : 12), static_cast<uint32_t>(scale));
				if (header.wide)
					put64(movieHeader.data() + payload + 24, movieDuration);
				else
					put32(movieHeader.data() + payload + 16, static_cast<uint32_t>(movieDuration));
				put32(movieHeader.data() + payload + (header.wide ? 108 : 96), audioTrackId + 1);
			}
			if (hasFtyp)
			{
				Patch brand;
				brand.offset = 8;
				brand.size = 4;
				memcpy(brand.bytes.data(), "mp42", 4);
				patches.push_back(brand);
			}
			{
				Patch oldMovie;
				oldMovie.offset = moovStart + 4;
				oldMovie.size = 4;
				memcpy(oldMovie.bytes.data(), "free", 4);
				patches.push_back(oldMovie);
			}
			std::sort(
				patches.begin(), patches.end(), [](const Patch& a, const Patch& b) { return a.offset < b.offset; });
			for (size_t i = 1; i < patches.size(); ++i)
				if (patches[i].offset < patches[i - 1].offset + patches[i - 1].size)
					fail(replacement, "the file has boxes that overlap");
			const uint64_t outputPrefix = ftyp.size() + static_cast<uint64_t>(sourceSize);
			const uint64_t audioBoxSize = 8 + audio.dataSize;
			const uint64_t chunkOffset = outputPrefix + (audioBoxSize > std::numeric_limits<uint32_t>::max() ? 16 : 8);
			const uint64_t mediaDuration = rawFrames;

			ByteWriter movie;
			{
				const size_t moovBox = movie.beginBox("moov");
				movie.bytesOf(movieHeader.data(), movieHeader.size());
				movie.bytesOf(videoTrack.data(), videoTrack.size());
				writeAudioTrack(movie, audio, audioTrackId, static_cast<uint32_t>(rate),
					static_cast<uint32_t>(mediaDuration), static_cast<uint32_t>(emptyEdit),
					static_cast<uint32_t>(audioEdit), audio.delay, chunkOffset);
				movie.endBox(moovBox);
			}

			const std::string tempPath = replacement.target + ".part";
			bool done = false;
			try
			{
				{
					const File target = openFile(tempPath, "wb");
					if (!target)
						fail(replacement, "can't write " + tempPath + ": " + lastError());
					uint64_t written = 0;
					if (!hasFtyp)
					{
						if (std::fwrite(ftyp.data(), 1, ftyp.size(), target.get()) != ftyp.size())
							fail(replacement, "can't write " + tempPath + ": " + lastError());
						written += ftyp.size();
					}
					uint64_t position = 0;
					for (const Patch& patch : patches)
					{
						copyRange(source.get(), target.get(), position, patch.offset - position);
						if (std::fwrite(patch.bytes.data(), 1, patch.size, target.get()) != patch.size)
							fail(replacement, "can't write " + tempPath + ": " + lastError());
						written += patch.offset - position + patch.size;
						position = patch.offset + patch.size;
					}
					copyRange(source.get(), target.get(), position, static_cast<uint64_t>(sourceSize) - position);
					written += static_cast<uint64_t>(sourceSize) - position;
					if (written != outputPrefix)
						fail(replacement,
							"internal error: the copied video is " + std::to_string(written) + " bytes, not " +
								std::to_string(outputPrefix));
					// The new audio's movie data box.
					ByteWriter mdatHeader;
					if (audioBoxSize > std::numeric_limits<uint32_t>::max())
					{
						mdatHeader.u32(1);
						mdatHeader.text("mdat");
						mdatHeader.u64(audioBoxSize);
					}
					else
					{
						mdatHeader.u32(static_cast<uint32_t>(audioBoxSize));
						mdatHeader.text("mdat");
					}
					if (std::fwrite(mdatHeader.bytes.data(), 1, mdatHeader.bytes.size(), target.get()) !=
						mdatHeader.bytes.size())
						fail(replacement, "can't write " + tempPath + ": " + lastError());
					const File mp3 = openFile(replacement.audio, "rb");
					if (!mp3)
						fail(replacement, "can't read its new audio: " + lastError());
					copyRange(mp3.get(), target.get(), audio.dataStart, audio.dataSize);
					if (std::fwrite(movie.bytes.data(), 1, movie.bytes.size(), target.get()) != movie.bytes.size())
						fail(replacement, "can't write " + tempPath + ": " + lastError());
					if (std::fflush(target.get()) != 0)
						fail(replacement, "can't write " + tempPath + ": " + lastError());
				}
				if (!replacement.overwrite && fs::exists(fs::u8path(replacement.target), error))
					fail(replacement, "the file " + replacement.target + " exists already");
				if (replacement.overwrite)
					fs::remove(fs::u8path(replacement.target), error);
				fs::rename(fs::u8path(tempPath), fs::u8path(replacement.target), error);
				if (error)
					fail(replacement, "can't write " + replacement.target + ": " + error.message());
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
