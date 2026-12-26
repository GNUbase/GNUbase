// SPDX-License-Identifier: GPL-3.0-or-later
#include "engine/audiofile/aacreader.h"

#include "engine/audiofile/aacchannels.h"
#include "engine/audiofile/channelorder.h"
#include "engine/audiofile/moviereader.h"

#include <neaacdec.h>

#include <algorithm>
#include <array>
#include <charconv>
#include <cstdint>
#include <cstring>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

// AAC decoding is FAAD2's. What it doesn't do is GNUbase's: finding the blocks of an M4A or MP4 file in its sample
// tables and movie fragments, and of an ADTS stream in its frame headers, and the gapless length. Where the blocks are
// is read when the file is opened, and the blocks one by one when they are decoded.
namespace gnubase::engine::detail
{
	namespace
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

		// The movie box and what it holds is read into memory, a few kilobytes for a song. More than this is not an
		// audio file.
		constexpr uint64_t g_maxMovieBytes = 256ULL << 20U;
		// Blocks of 1024 frames: about four days at 44.1 kHz.
		constexpr uint64_t g_maxUnits = 1ULL << 24U;
		// What a block decodes to depends on what its decoder has decoded before: the noise generators of noise
		// substitution and SBR run on, and SBR's settings come in a header only now and then. So a new decoder is
		// started every so many blocks, for reading on as for a seek, which makes a block's signal depend on the
		// block alone.
		constexpr size_t g_gridUnits = 256;
		// The blocks a new decoder decodes unheard first: for the overlap of the transform, and with SBR enough of
		// them that a header is among them (encoders send one at least every second or so).
		constexpr size_t g_prerollUnits = 4;
		constexpr size_t g_sbrPrerollUnits = 32;
		// SBR's decoder delays its output by 481 frames of the core, two output frames each.
		constexpr int64_t g_sbrDelayFrames = 962;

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

		View requireBox(const View& parent, uint32_t type, const char* what)
		{
			if (const std::optional<View> found = findBox(parent, type))
				return *found;
			throw ParseError(std::string("no ") + what);
		}

		// One block of AAC: its bytes in the file. For an ADTS stream with the frame header, which FAAD2 reads.
		struct Unit
		{
			uint64_t offset = 0;
			uint32_t size = 0;
		};

		struct Stream
		{
			bool adts = false;
			std::vector<uint8_t> config; // M4A: the AudioSpecificConfig
			std::vector<Unit> units;
			Span total;  // all the file's blocks hold, from its sample table
			Span skip;   // the frames before the audio starts, the encoder's delay
			Span length; // the frames of audio
			// iTunSMPB's delay, padding and length added up: what all the blocks hold, in the unit the tag counts in.
			uint64_t tagTotal = 0;
			// A fragmented file: the audio track and its blocks' size and duration where a fragment gives none.
			bool fragmented = false;
			uint32_t track = 0;
			uint32_t defaultSize = 0;
			uint32_t defaultDuration = 0;
			uint64_t ticks = 0; // the duration of all blocks, in the media's time scale
			uint32_t mediaScale = 0;
			std::optional<MovieAudio> movie; // PCM or MP3 instead of AAC, as in video files (#479)
		};

		void readInto(std::FILE* file, int64_t at, void* bytes, size_t size)
		{
			if (!seekFile(file, at, SEEK_SET) || std::fread(bytes, 1, size, file) != size)
				throw ParseError("the file is cut off");
		}

		// The MPEG-4 audio object types that carry AAC in a sample entry's esds box: MPEG-4 audio, and MPEG-2 AAC Main,
		// LC and SSR.
		bool isAacObjectType(uint32_t type)
		{
			return type == 0x40 || (type >= 0x66 && type <= 0x68);
		}

		// An esds box: the descriptors an MP4 file's audio sample entry carries, with the object type and the
		// decoder's configuration in them. Each descriptor has a tag, a length of up to four bytes with seven bits
		// each, and a payload; descriptors nest: the elementary stream holds the decoder, which holds what it needs to
		// start, so a file that goes deeper than that is damaged.
		void readDescriptors(const View& view, Stream& stream, uint32_t& objectType, int depth = 0)
		{
			if (depth > 2)
				throw ParseError("the decoder configuration (esds box) nests too deep");
			size_t at = 0;
			while (at < view.size)
			{
				const uint32_t tag = view.u8(at++);
				uint64_t length = 0;
				for (int i = 0; i < 4; ++i)
				{
					const uint32_t byte = view.u8(at++);
					length = (length << 7U) | (byte & 0x7fU);
					if ((byte & 0x80U) == 0)
						break;
				}
				const View payload = view.sub(at, length);
				at += static_cast<size_t>(length);
				if (tag == 3) // the elementary stream: its ID, flags and what they say follows
				{
					const uint32_t flags = payload.u8(2);
					size_t skip = 3;
					if ((flags & 0x80U) != 0)
						skip += 2;
					if ((flags & 0x40U) != 0)
						skip += 1 + payload.u8(skip);
					if ((flags & 0x20U) != 0)
						skip += 2;
					readDescriptors(payload.from(skip), stream, objectType, depth + 1);
				}
				else if (tag == 4) // the decoder: object type, stream type, buffer size and two bit rates
				{
					objectType = payload.u8(0);
					readDescriptors(payload.from(13), stream, objectType, depth + 1);
				}
				else if (tag == 5) // what the decoder needs to start
				{
					stream.config.assign(payload.data, payload.data + payload.size);
				}
			}
		}

		// The kinds of PCM that MOV and MP4 files have, from a sample entry and the boxes in it; none for another
		// codec.
		std::optional<MovieAudio> pcmOf(uint32_t type, const View& entry, uint32_t version)
		{
			constexpr std::array<uint32_t, 9> types{fourcc("sowt"), fourcc("twos"), fourcc("raw "), fourcc("in24"),
				fourcc("in32"), fourcc("fl32"), fourcc("fl64"), fourcc("lpcm"), fourcc("ipcm")};
			if (std::find(types.begin(), types.end(), type) == types.end() && type != fourcc("fpcm"))
				return std::nullopt;
			MovieAudio audio;
			audio.channels = static_cast<int>(entry.u16(16));
			audio.bits = static_cast<int>(entry.u16(18));
			audio.sampleRate = entry.u32(24) / 65536.0;
			audio.bigEndian = type != fourcc("sowt");
			audio.floating = type == fourcc("fl32") || type == fourcc("fl64") || type == fourcc("fpcm");
			audio.isUnsigned = type == fourcc("raw ");
			if (type == fourcc("in24"))
				audio.bits = 24;
			else if (type == fourcc("in32") || type == fourcc("fl32"))
				audio.bits = 32;
			else if (type == fourcc("fl64"))
				audio.bits = 64;
			if (version == 2) // the sample rate, channels, bits and flags are in the fields that it adds
			{
				const uint64_t rate = entry.u64(32);
				std::memcpy(&audio.sampleRate, &rate, sizeof(rate));
				audio.channels = static_cast<int>(std::min(entry.u32(40), uint32_t{1000}));
				audio.bits = static_cast<int>(std::min(entry.u32(48), uint32_t{1000}));
				const uint32_t flags = entry.u32(52);
				audio.floating = (flags & 1U) != 0;
				audio.bigEndian = (flags & 2U) != 0;
				audio.isUnsigned = audio.bits == 8 && (flags & 4U) == 0;
				return audio;
			}
			const View children = entry.from(version == 0 ? 28 : 44);
			if (const std::optional<View> wave = findBox(children, fourcc("wave")))
				if (const std::optional<View> little = findBox(*wave, fourcc("enda")); little && little->u16(0) != 0)
					audio.bigEndian = false;
			if (const std::optional<View> config = findBox(children, fourcc("pcmC"))) // MP4's
			{
				audio.bigEndian = (config->u8(4) & 1U) == 0;
				audio.bits = static_cast<int>(config->u8(5));
			}
			return audio;
		}

		// The sample entry of an audio track: its codec, and for AAC the decoder's configuration.
		void readSampleEntry(const View& stsd, Stream& stream)
		{
			bool found = false;
			forEachBox(stsd.from(8),
				[&](uint32_t type, const View& entry)
				{
					if (found)
						return;
					found = true;
					const uint32_t version = entry.u16(8);
					stream.movie = pcmOf(type, entry, version);
					if (stream.movie)
						return;
					if (type == fourcc(".mp3"))
					{
						stream.movie.emplace().mp3 = true;
						return;
					}
					if (type != fourcc("mp4a"))
					{
						std::string name(4, ' ');
						for (size_t i = 0; i < 4; ++i)
							name[i] = static_cast<char>((type >> (24U - (8U * i))) & 0xffU);
						throw ParseError("its audio ('" + name + "') is neither AAC, PCM nor MP3");
					}
					// AudioSampleEntry: 6 reserved bytes, the data reference, then the sound description version
					// and, from version 1 on, 16 more bytes. Version 2 describes more than AAC takes.
					if (version > 1)
						throw ParseError("the audio sample description is not one that AAC files use");
					const View children = entry.from(version == 0 ? 28 : 44);
					uint32_t objectType = 0;
					std::optional<View> esds = findBox(children, fourcc("esds"));
					if (!esds)
						if (const std::optional<View> wave = findBox(children, fourcc("wave")))
							esds = findBox(*wave, fourcc("esds"));
					if (!esds)
						throw ParseError("no decoder configuration (esds box)");
					readDescriptors(esds->from(4), stream, objectType);
					if (objectType == 0x69 || objectType == 0x6b) // MPEG-2 and MPEG-1 audio
					{
						stream.movie.emplace().mp3 = true;
						return;
					}
					if (!isAacObjectType(objectType))
						throw ParseError("the audio is not AAC (object type " + std::to_string(objectType) + ")");
					if (stream.config.empty())
						throw ParseError("no decoder configuration");
				});
			if (!found)
				throw ParseError("no audio sample entry");
		}

		// The blocks of an audio track from its chunk offsets, the samples per chunk and the sample sizes.
		void readSampleTables(const View& stbl, uint64_t fileSize, Stream& stream)
		{
			const View sizes = requireBox(stbl, fourcc("stsz"), "sample size table (stsz box)");
			const View runs = requireBox(stbl, fourcc("stsc"), "sample-to-chunk table (stsc box)");
			const std::optional<View> chunks32 = findBox(stbl, fourcc("stco"));
			const std::optional<View> chunks64 = findBox(stbl, fourcc("co64"));
			if (!chunks32 && !chunks64)
				throw ParseError("no chunk offset table (stco box)");
			const View& offsets = chunks32 ? *chunks32 : *chunks64;
			const size_t offsetBytes = chunks32 ? 4 : 8;

			const uint32_t sampleSize = sizes.u32(4);
			const uint32_t samples = sizes.u32(8);
			const uint32_t chunkCount = offsets.u32(4);
			const uint32_t runCount = runs.u32(4);
			// A fragmented file's tables are empty: its movie fragments list the blocks.
			if (stream.fragmented && samples == 0)
				return;
			if (samples == 0 || samples > g_maxUnits || chunkCount == 0 || runCount == 0)
				throw ParseError("the audio has no blocks");
			if (static_cast<uint64_t>(samples) * std::max(sampleSize, uint32_t{1}) > fileSize)
				throw ParseError("the file is cut off in its audio data");
			const View sizeList = sampleSize == 0 ? sizes.sub(12, static_cast<uint64_t>(samples) * 4) : View{};
			const View offsetList = offsets.sub(8, static_cast<uint64_t>(chunkCount) * offsetBytes);
			const View runList = runs.sub(8, static_cast<uint64_t>(runCount) * 12);

			stream.units.reserve(samples);
			size_t run = 0;
			for (uint32_t chunk = 0; chunk < chunkCount && stream.units.size() < samples; ++chunk)
			{
				while (run + 1 < runCount && runList.u32((run + 1) * 12) <= chunk + 1)
					++run;
				uint64_t offset = chunks32 ? offsetList.u32(chunk * 4ULL) : offsetList.u64(chunk * 8ULL);
				const uint32_t inChunk = runList.u32((run * 12) + 4);
				for (uint32_t i = 0; i < inChunk && stream.units.size() < samples; ++i)
				{
					const uint32_t size = sampleSize != 0 ? sampleSize : sizeList.u32(stream.units.size() * 4ULL);
					if (offset > fileSize || size > fileSize - offset)
						throw ParseError("the file is cut off in its audio data");
					stream.units.push_back({offset, size});
					offset += size;
				}
			}
			if (stream.units.size() != samples)
				throw ParseError("the sample tables disagree on the number of blocks");
		}

		// The PCM of an audio track. Its sample tables count frames, which are too many to list, so this goes by
		// chunks, the frames next to each other in the file.
		void readPcmChunks(const View& stbl, uint64_t fileSize, uint32_t mediaScale, MovieAudio& audio)
		{
			const View runs = requireBox(stbl, fourcc("stsc"), "sample-to-chunk table (stsc box)").from(4);
			const std::optional<View> chunks32 = findBox(stbl, fourcc("stco"));
			const View offsets =
				(chunks32 ? *chunks32 : requireBox(stbl, fourcc("co64"), "chunk offset table (stco box)")).from(4);
			if (!(audio.sampleRate > 0.0)) // 16 bits don't hold rates from 65536 Hz on
				audio.sampleRate = mediaScale;
			const auto frameBytes = static_cast<uint64_t>(audio.channels) * static_cast<uint64_t>(audio.bits) / 8;
			const uint32_t runCount = runs.u32(0);
			const uint32_t chunkCount = offsets.u32(0);
			runs.need(4, static_cast<uint64_t>(runCount) * 12);
			if (runCount == 0 && chunkCount != 0)
				throw ParseError("the sample tables disagree on the number of blocks");
			size_t run = 0;
			for (uint32_t chunk = 0; chunk < chunkCount; ++chunk)
			{
				while (run + 1 < runCount && runs.u32(4 + ((run + 1) * 12)) <= chunk + 1)
					++run;
				const uint64_t offset = chunks32 ? offsets.u32(4 + (chunk * 4ULL)) : offsets.u64(4 + (chunk * 8ULL));
				const uint64_t size = runs.u32(4 + (run * 12) + 4) * frameBytes;
				if (offset > fileSize || size > fileSize - offset)
					throw ParseError("the file is cut off in its audio data");
				if (size != 0)
					audio.pieces.push_back({offset, size});
			}
		}

		// Ticks and the time scale of a media header or movie header box: version 0 has 32-bit times, version 1 64-bit.
		uint32_t timeScaleOf(const View& header)
		{
			return header.u8(0) == 1 ? header.u32(20) : header.u32(12);
		}

		// The edit list's first piece of audio: where in the media it starts, and for how long (the movie's time scale)
		// it plays; empty edits before it, which delay the start, are left out.
		void readEditList(const View& elst, uint32_t movieScale, uint32_t mediaScale, Stream& stream)
		{
			const bool wide = elst.u8(0) == 1;
			const uint32_t count = elst.u32(4);
			const size_t stride = wide ? 20 : 12;
			for (uint32_t i = 0; i < count; ++i)
			{
				const size_t at = 8 + (i * stride);
				const uint64_t duration = wide ? elst.u64(at) : elst.u32(at);
				const int64_t start =
					wide ? static_cast<int64_t>(elst.u64(at + 8)) : static_cast<int32_t>(elst.u32(at + 4));
				if (start < 0)
					continue;
				stream.skip = {static_cast<uint64_t>(start), mediaScale, true};
				if (duration != 0 && movieScale != 0)
					stream.length = {duration, movieScale, true};
				return;
			}
		}

		// iTunes' gapless tag: text of hexadecimal numbers, the second the encoder delay in frames, the fourth the
		// number of frames of audio. Exact, unlike an edit list in the movie's time scale of milliseconds.
		bool readGaplessItems(const View& list, Stream& stream)
		{
			std::optional<uint64_t> skip;
			std::optional<uint64_t> length;
			uint64_t total = 0;
			forEachBox(list,
				[&](uint32_t type, const View& item)
				{
					if (type != fourcc("----") || skip)
						return;
					const std::optional<View> name = findBox(item, fourcc("name"));
					const std::optional<View> data = findBox(item, fourcc("data"));
					if (!name || !data || name->size < 4 || data->size < 8)
						return;
					const std::string_view label(reinterpret_cast<const char*>(name->data) + 4, name->size - 4);
					if (label != "iTunSMPB")
						return;
					std::istringstream words(
						std::string(reinterpret_cast<const char*>(data->data) + 8, data->size - 8));
					std::array<uint64_t, 4> numbers{};
					for (uint64_t& number : numbers)
					{
						std::string word;
						if (!(words >> word))
							return;
						const auto [end, error] = std::from_chars(word.data(), word.data() + word.size(), number, 16);
						if (error != std::errc() || end != word.data() + word.size())
							return;
					}
					if (numbers[3] == 0)
						return;
					skip = numbers[1];
					length = numbers[3];
					total = numbers[1] + numbers[2] + numbers[3];
				});
			if (!skip || !length)
				return false;
			stream.skip = {*skip, 0, true};
			stream.length = {*length, 0, true};
			stream.tagTotal = total;
			return true;
		}

		bool readGaplessInMeta(const View& meta, size_t skip, Stream& stream)
		{
			try
			{
				const std::optional<View> list = findBox(meta.from(skip), fourcc("ilst"));
				return list && readGaplessItems(*list, stream);
			}
			catch (const ParseError&)
			{
				return false;
			}
		}

		// The tag is optional: a damaged or unusual one falls back to the edit list or the sample table rather than
		// refusing the file. The meta box comes both as an ISO full box, with four bytes of version and flags, and as
		// QuickTime's, without them.
		bool readGaplessTag(const View& moov, Stream& stream)
		{
			try
			{
				const std::optional<View> udta = findBox(moov, fourcc("udta"));
				const std::optional<View> meta = udta ? findBox(*udta, fourcc("meta")) : std::nullopt;
				if (!meta)
					return false;
				return readGaplessInMeta(*meta, 4, stream) || readGaplessInMeta(*meta, 0, stream);
			}
			catch (const ParseError&)
			{
				return false;
			}
		}

		// The first audio track of the movie box; false if it has none.
		bool readTrack(const View& trak, const View& moov, uint32_t movieScale, uint64_t fileSize, Stream& stream)
		{
			const std::optional<View> mdia = findBox(trak, fourcc("mdia"));
			if (!mdia)
				return false;
			const std::optional<View> handler = findBox(*mdia, fourcc("hdlr"));
			if (!handler || handler->u32(8) != fourcc("soun"))
				return false;
			const uint32_t mediaScale = timeScaleOf(requireBox(*mdia, fourcc("mdhd"), "media header (mdhd box)"));
			const View minf = requireBox(*mdia, fourcc("minf"), "media information (minf box)");
			const View stbl = requireBox(minf, fourcc("stbl"), "sample table (stbl box)");
			readSampleEntry(requireBox(stbl, fourcc("stsd"), "sample description (stsd box)"), stream);
			stream.mediaScale = mediaScale;
			if (const std::optional<View> extends = findBox(moov, fourcc("mvex")))
			{
				stream.fragmented = true;
				const View header = requireBox(trak, fourcc("tkhd"), "track header (tkhd box)");
				stream.track = header.u32(header.u8(0) == 1 ? 20 : 12);
				forEachBox(*extends,
					[&](uint32_t type, const View& trex)
					{
						if (type == fourcc("trex") && trex.u32(4) == stream.track)
						{
							stream.defaultDuration = trex.u32(12);
							stream.defaultSize = trex.u32(16);
						}
					});
			}
			if (stream.movie && !stream.movie->mp3)
				readPcmChunks(stbl, fileSize, mediaScale, *stream.movie);
			else
				readSampleTables(stbl, fileSize, stream);

			// All the blocks together last what the time-to-sample table says: the last block may be a short one.
			if (const std::optional<View> times = findBox(stbl, fourcc("stts")); times && mediaScale != 0)
			{
				const uint32_t count = times->u32(4);
				uint64_t ticks = 0;
				for (uint32_t i = 0; i < count; ++i)
					ticks += static_cast<uint64_t>(times->u32(8 + (i * 8ULL))) * times->u32(12 + (i * 8ULL));
				stream.ticks = ticks;
			}

			if (!readGaplessTag(moov, stream))
				if (const std::optional<View> edits = findBox(trak, fourcc("edts")))
					if (const std::optional<View> elst = findBox(*edits, fourcc("elst")))
						readEditList(*elst, movieScale, mediaScale, stream);
			return true;
		}

		// A box at the top level of the file: its type, and where its payload is.
		struct TopBox
		{
			uint32_t type = 0;
			int64_t start = 0;
			int64_t payload = 0;
			int64_t end = 0;
		};

		TopBox topBoxAt(std::FILE* file, int64_t at, int64_t fileSize)
		{
			std::array<uint8_t, 16> header{};
			readInto(file, at, header.data(), 8);
			const View top{header.data(), header.size()};
			uint64_t size = top.u32(0);
			const uint32_t type = top.u32(4);
			uint64_t headerSize = 8;
			if (size == 1)
			{
				readInto(file, at, header.data(), 16);
				size = top.u64(8);
				headerSize = 16;
			}
			else if (size == 0)
			{
				size = static_cast<uint64_t>(fileSize - at);
			}
			if (size < headerSize || size > static_cast<uint64_t>(fileSize - at))
				throw ParseError(type == fourcc("moov") ? "the movie box is cut off" : "the file is cut off");
			return {type, at, at + static_cast<int64_t>(headerSize), at + static_cast<int64_t>(size)};
		}

		std::vector<uint8_t> payloadOf(std::FILE* file, const TopBox& box)
		{
			if (static_cast<uint64_t>(box.end - box.payload) > g_maxMovieBytes)
				throw ParseError("the movie box is too large");
			std::vector<uint8_t> payload(static_cast<size_t>(box.end - box.payload));
			readInto(file, box.payload, payload.data(), payload.size());
			return payload;
		}

		// A track fragment (traf box) of the audio track: its blocks follow each other in runs (trun boxes), at places
		// counted from the fragment's start or from a place the fragment's header (tfhd) gives.
		void readTrackFragment(const View& traf, int64_t fragmentStart, bool first, uint64_t fileSize, Stream& stream)
		{
			const View header = requireBox(traf, fourcc("tfhd"), "track fragment header (tfhd box)");
			if (header.u32(4) != stream.track)
				return;
			const uint32_t flags = header.u32(0) & 0xffffffU;
			auto base = static_cast<uint64_t>(fragmentStart);
			uint32_t duration = stream.defaultDuration;
			uint32_t size = stream.defaultSize;
			size_t at = 8;
			if ((flags & 0x1U) != 0)
			{
				base = header.u64(at);
				at += 8;
			}
			else if ((flags & 0x20000U) == 0 && !first)
			{
				throw ParseError("fragments that continue another track's data are not supported");
			}
			if ((flags & 0x2U) != 0) // the sample description
				at += 4;
			if ((flags & 0x8U) != 0)
			{
				duration = header.u32(at);
				at += 4;
			}
			if ((flags & 0x10U) != 0)
				size = header.u32(at);

			uint64_t offset = base;
			forEachBox(traf,
				[&](uint32_t type, const View& run)
				{
					if (type != fourcc("trun"))
						return;
					const uint32_t has = run.u32(0) & 0xffffffU;
					const uint32_t count = run.u32(4);
					size_t entry = 8;
					if ((has & 0x1U) != 0) // where the run's data starts, from the base; else after the run before
					{
						offset =
							base + static_cast<uint64_t>(static_cast<int64_t>(static_cast<int32_t>(run.u32(entry))));
						entry += 4;
					}
					if ((has & 0x4U) != 0)
						entry += 4;
					if (count > g_maxUnits - stream.units.size())
						throw ParseError("the file is too long");
					for (uint32_t i = 0; i < count; ++i)
					{
						uint32_t blockDuration = duration;
						uint32_t blockSize = size;
						if ((has & 0x100U) != 0)
						{
							blockDuration = run.u32(entry);
							entry += 4;
						}
						if ((has & 0x200U) != 0)
						{
							blockSize = run.u32(entry);
							entry += 4;
						}
						entry += ((has & 0x400U) != 0 ? 4 : 0) + ((has & 0x800U) != 0 ? 4 : 0);
						// No empty block: they would let a tiny file claim millions.
						if (blockSize == 0 || offset > fileSize || blockSize > fileSize - offset)
							throw ParseError("the file is cut off in its audio data");
						stream.units.push_back({offset, blockSize});
						stream.ticks += blockDuration;
						offset += blockSize;
					}
				});
		}

		// The movie fragments (moof boxes) after the movie box.
		void readFragments(std::FILE* file, int64_t at, int64_t fileSize, Stream& stream)
		{
			while (at + 8 <= fileSize)
			{
				const TopBox box = topBoxAt(file, at, fileSize);
				if (box.type == fourcc("moof"))
				{
					const std::vector<uint8_t> fragment = payloadOf(file, box);
					bool first = true;
					forEachBox(View{fragment.data(), fragment.size()},
						[&](uint32_t type, const View& traf)
						{
							if (type != fourcc("traf"))
								return;
							readTrackFragment(traf, box.start, first, static_cast<uint64_t>(fileSize), stream);
							first = false;
						});
				}
				at = box.end;
			}
		}

		Stream readMp4(std::FILE* file, int64_t fileSize)
		{
			std::vector<uint8_t> movie;
			int64_t at = 0;
			while (at + 8 <= fileSize && movie.empty())
			{
				const TopBox box = topBoxAt(file, at, fileSize);
				if (box.type == fourcc("moov"))
					movie = payloadOf(file, box);
				at = box.end;
			}
			if (movie.empty())
				throw ParseError("no movie box: the file is cut off or not an MP4 file");

			Stream stream;
			const View moov{movie.data(), movie.size()};
			uint32_t movieScale = 0;
			if (const std::optional<View> header = findBox(moov, fourcc("mvhd")))
				movieScale = timeScaleOf(*header);
			bool found = false;
			forEachBox(moov,
				[&](uint32_t type, const View& trak)
				{
					if (type == fourcc("trak") && !found)
						found = readTrack(trak, moov, movieScale, static_cast<uint64_t>(fileSize), stream);
				});
			if (!found)
				throw ParseError("no audio track");
			if (stream.fragmented)
				readFragments(file, at, fileSize, stream);
			if (stream.units.empty() && (!stream.movie || stream.movie->pieces.empty()))
				throw ParseError("the audio has no blocks");
			stream.total = {stream.ticks, stream.mediaScale, stream.ticks != 0 && stream.mediaScale != 0};
			return stream;
		}

		// An ADTS frame header: 12 bits of sync, a layer of 0, and 13 bits of frame length. Its length in bytes, or 0
		// when it isn't one.
		struct AdtsFrame
		{
			uint32_t length = 0;
			uint32_t headerSize = 0;
			uint32_t blocks = 1;
		};

		AdtsFrame adtsFrameAt(const std::array<uint8_t, 9>& bytes)
		{
			if (bytes[0] != 0xffU || (bytes[1] & 0xf6U) != 0xf0U)
				return {};
			const uint32_t sampleRateIndex = (bytes[2] >> 2U) & 0xfU;
			AdtsFrame frame;
			frame.headerSize = (bytes[1] & 1U) != 0 ? 7 : 9; // a checksum follows when the protection bit is clear
			frame.length = ((bytes[3] & 3U) << 11U) | (static_cast<uint32_t>(bytes[4]) << 3U) | (bytes[5] >> 5U);
			frame.blocks = (bytes[6] & 3U) + 1;
			if (sampleRateIndex > 12 || frame.length < frame.headerSize)
				return {};
			return frame;
		}

		// Where the ADTS frames start: after an ID3v2 tag, if the file has one; -1 if there is no frame there.
		int64_t adtsStart(std::FILE* file)
		{
			std::array<uint8_t, 10> tag{};
			if (!seekFile(file, 0, SEEK_SET))
				return -1;
			const size_t size = std::fread(tag.data(), 1, tag.size(), file);
			int64_t start = 0;
			if (size == tag.size() && std::memcmp(tag.data(), "ID3", 3) == 0)
			{
				// The tag's size has four bytes of seven bits each, not counting its header and an optional footer.
				start = 10 +
					static_cast<int64_t>(((tag[6] & 0x7fU) << 21U) | ((tag[7] & 0x7fU) << 14U) |
						((tag[8] & 0x7fU) << 7U) | (tag[9] & 0x7fU)) +
					((tag[5] & 0x10U) != 0 ? 10 : 0);
				if (!seekFile(file, start, SEEK_SET))
					return -1;
				if (std::fread(tag.data(), 1, 2, file) != 2)
					return -1;
			}
			else if (size < 2)
			{
				return -1;
			}
			return tag[0] == 0xffU && (tag[1] & 0xf6U) == 0xf0U ? start : -1;
		}

		uint32_t littleU32(const uint8_t* bytes)
		{
			return static_cast<uint32_t>(bytes[0]) | (static_cast<uint32_t>(bytes[1]) << 8U) |
				(static_cast<uint32_t>(bytes[2]) << 16U) | (static_cast<uint32_t>(bytes[3]) << 24U);
		}

		// Where the ADTS audio ends: before an ID3v1 tag and an APEv2 tag, in that order at the end of the file, as
		// taggers write them after raw AAC streams.
		int64_t adtsEnd(std::FILE* file, int64_t fileSize)
		{
			int64_t end = fileSize;
			if (end >= 128)
			{
				std::array<uint8_t, 3> tag{};
				if (seekFile(file, end - 128, SEEK_SET) && std::fread(tag.data(), 1, tag.size(), file) == tag.size() &&
					std::memcmp(tag.data(), "TAG", 3) == 0)
					end -= 128;
			}
			if (end >= 32)
			{
				std::array<uint8_t, 32> footer{};
				if (seekFile(file, end - 32, SEEK_SET) &&
					std::fread(footer.data(), 1, footer.size(), file) == footer.size() &&
					std::memcmp(footer.data(), "APETAGEX", 8) == 0)
				{
					const uint32_t size = littleU32(footer.data() + 12);
					const uint32_t flags = littleU32(footer.data() + 20);
					if (size < 32U || size > static_cast<uint64_t>(end))
						throw ParseError("the tag at the end of the file is damaged");
					end -= static_cast<int64_t>(size);
					if ((flags & 0x80000000U) != 0 && end >= 32)
					{
						std::array<uint8_t, 8> header{};
						if (seekFile(file, end - 32, SEEK_SET) &&
							std::fread(header.data(), 1, header.size(), file) == header.size() &&
							std::memcmp(header.data(), "APETAGEX", 8) == 0)
							end -= 32;
					}
				}
			}
			return end;
		}

		Stream readAdts(std::FILE* file, int64_t fileSize)
		{
			Stream stream;
			stream.adts = true;
			const int64_t end = adtsEnd(file, fileSize);
			int64_t at = adtsStart(file);
			if (at < 0)
				throw ParseError("not an AAC file");
			while (at < end)
			{
				std::array<uint8_t, 9> bytes{};
				if (!seekFile(file, at, SEEK_SET))
					throw ParseError("the file can't be read");
				const size_t got = std::fread(bytes.data(), 1, bytes.size(), file);
				const AdtsFrame frame = adtsFrameAt(bytes);
				if (frame.length == 0)
					throw ParseError(
						stream.units.empty() ? "not an AAC file" : "damaged AAC data at byte " + std::to_string(at));
				if (got < frame.headerSize || at + frame.length > end)
					throw ParseError("the file is cut off in the middle of a frame");
				if (frame.blocks != 1)
					throw ParseError("frames with several blocks are not supported");
				if (stream.units.size() >= g_maxUnits)
					throw ParseError("the file is too long");
				stream.units.push_back({static_cast<uint64_t>(at), frame.length});
				at += frame.length;
			}
			if (stream.units.empty())
				throw ParseError("not an AAC file");
			return stream;
		}

		struct DecoderCloser
		{
			void operator()(void* decoder) const { NeAACDecClose(decoder); }
		};

		using Decoder = std::unique_ptr<void, DecoderCloser>;

		// The channel positions FAAD2 reports as WAVEFORMATEXTENSIBLE speaker bits.
		uint32_t speakerOf(unsigned char position)
		{
			switch (position)
			{
			case FRONT_CHANNEL_CENTER:
				return 0x4;
			case FRONT_CHANNEL_LEFT:
				return 0x1;
			case FRONT_CHANNEL_RIGHT:
				return 0x2;
			case SIDE_CHANNEL_LEFT:
				return 0x200;
			case SIDE_CHANNEL_RIGHT:
				return 0x400;
			case BACK_CHANNEL_LEFT:
				return 0x10;
			case BACK_CHANNEL_RIGHT:
				return 0x20;
			case BACK_CHANNEL_CENTER:
				return 0x100;
			case LFE_CHANNEL:
				return 0x8;
			default:
				return 0;
			}
		}

		// Whether the file starts with one of the boxes that MP4 and MOV files do: older MOV files have no file type
		// box.
		bool isContainer(std::FILE* file)
		{
			std::array<uint8_t, 8> magic{};
			if (!seekFile(file, 0, SEEK_SET) || std::fread(magic.data(), 1, magic.size(), file) != magic.size())
				return false;
			const uint32_t type = View{magic.data(), magic.size()}.u32(4);
			return type == fourcc("ftyp") || type == fourcc("moov") || type == fourcc("mdat") ||
				type == fourcc("wide") || type == fourcc("free") || type == fourcc("skip");
		}

		class AacReader final : public AudioFileReader
		{
		public:
			AacReader(File file, const std::string& path, Stream stream)
				: m_file(std::move(file)), m_stream(std::move(stream))
			{
				std::optional<AacLayout> layout;
				if (!m_stream.adts)
					layout = aacConfigLayout(m_stream.config.data(), m_stream.config.size());
				else if (readUnit(0))
					layout = adtsLayout(m_bytes.data(), m_bytes.size());
				if (layout && !layout->decoderConfig.empty())
					m_stream.config = layout->decoderConfig;
				openDecoder(path);
				// FAAD2 gives no samples for the first block it decodes, which only fills the transform's overlap: it
				// stands for the encoder's first 1024 frames of priming. The second says what a block holds.
				NeAACDecFrameInfo frame{};
				NeAACDecFrameInfo second{};
				const bool decodes = decode(0, frame) != nullptr && frame.error == 0 && frame.channels != 0 &&
					m_stream.units.size() > 1 && decode(1, second) != nullptr && second.error == 0 &&
					second.channels == frame.channels && second.samples != 0;
				if (!decodes)
					throw AudioFileError("can't read " + path + ": the first blocks don't decode" +
						(frame.error != 0 ? std::string(": ") + NeAACDecGetErrorMessage(frame.error) : std::string()));
				m_info.format = AudioFormat::Aac;
				m_info.sampleFormat = SampleFormat::Float32;
				m_info.sampleRate = static_cast<double>(frame.samplerate);
				m_info.channels = frame.channels;
				m_unitFrames = second.samples / second.channels;
				m_prerollUnits = second.sbr != NO_SBR ? g_sbrPrerollUnits : g_prerollUnits;
				// Main and LTP (which LD can use too) predict a block from all the output before it, so a decoder
				// started in the middle gives wrong audio: only the first block is on their grid.
				if (frame.object_type == MAIN || frame.object_type == LTP || frame.object_type == ER_LTP ||
					frame.object_type == LD)
					m_gridUnits = g_maxUnits;
				m_order = sameOrder(frame.channels);
				if (frame.channels <= 8)
				{
					// The channels come in the stream's order, for the channel configurations C first (ISO/IEC
					// 14496-3), and go into WAVE's (#3117). FAAD2's channel_position is right for the configurations
					// and for mono and stereo, and only a guess for more channels with a program config element: see
					// aacchannels.h.
					std::array<uint32_t, 8> speakers{};
					if (!layout || frame.channels <= 2)
						for (size_t i = 0; i < frame.channels; ++i)
							speakers[i] = speakerOf(frame.channel_position[i]);
					else if (layout->channels == frame.channels)
						speakers = layout->speakers;
					m_order = waveOrder(speakers, frame.channels);
					if (std::find(speakers.begin(), speakers.begin() + frame.channels, 0U) ==
						speakers.begin() + frame.channels)
						m_info.channelSpeakers = inOrder(speakers, m_order);
				}

				// The audio is what the file's metadata says, less what can't be decoded: the first block. A file
				// without any starts after it, as FAAD2 does; the end is where the blocks or the sample table end.
				const auto blocks = static_cast<int64_t>(m_stream.units.size() * m_unitFrames);
				int64_t end = blocks;
				if (m_stream.total.known)
					end = std::min(end, framesOf(m_stream.total, m_info.sampleRate, blocks));
				// iTunes counts HE-AAC's gapless numbers in frames of the core, half the output rate, and leaves the
				// SBR decoder's delay out of them, which FAAD2 leaves in its output.
				const bool coreRate = m_stream.tagTotal != 0 && m_stream.total.known &&
					static_cast<int64_t>(2 * m_stream.tagTotal) == framesOf(m_stream.total, m_info.sampleRate, blocks);
				const int64_t scale = coreRate ? 2 : 1;
				const int64_t delay = coreRate ? g_sbrDelayFrames : 0;
				const int64_t start =
					m_stream.skip.known ? (scale * framesOf(m_stream.skip, m_info.sampleRate, blocks)) + delay : 0;
				if (m_stream.length.known)
				{
					const int64_t left = std::max<int64_t>(blocks - start, 0);
					end = std::min(end, start + (scale * framesOf(m_stream.length, m_info.sampleRate, left)));
				}
				m_skip = std::max<int64_t>(start, static_cast<int64_t>(m_unitFrames));
				m_info.frames = end - m_skip;
				if (m_info.frames <= 0)
					throw AudioFileError("can't read " + path + ": no audio");
				resetTo(0);
			}

			AacReader(const AacReader&) = delete;
			AacReader& operator=(const AacReader&) = delete;

			size_t read(float* buffer, size_t frames) override
			{
				const auto channels = static_cast<size_t>(m_info.channels);
				frames = std::min(frames, static_cast<size_t>(m_info.frames - m_position));
				size_t done = 0;
				while (done < frames)
				{
					if (m_bufferPos == m_bufferFrames && !decodeNext())
						break;
					const size_t take = std::min(frames - done, m_bufferFrames - m_bufferPos);
					std::memcpy(buffer + (done * channels), m_buffer.data() + (m_bufferPos * channels),
						take * channels * sizeof(float));
					done += take;
					m_bufferPos += take;
				}
				m_position += static_cast<int64_t>(done);
				return done;
			}

		protected:
			bool seekTo(time::Samples frame) override
			{
				resetTo(frame);
				return true;
			}

		private:
			void openDecoder(const std::string& path)
			{
				m_decoder.reset(NeAACDecOpen());
				if (!m_decoder)
					throw AudioFileError("can't read " + path + ": out of memory");
				NeAACDecConfigurationPtr configuration = NeAACDecGetCurrentConfiguration(m_decoder.get());
				configuration->outputFormat = FAAD_FMT_FLOAT;
				configuration->downMatrix = 0;
				if (NeAACDecSetConfiguration(m_decoder.get(), configuration) == 0)
					throw AudioFileError("can't read " + path + ": the decoder doesn't take its settings");
				unsigned long sampleRate = 0;
				unsigned char channels = 0;
				bool started = false;
				if (m_stream.adts)
				{
					if (readUnit(0))
						started = NeAACDecInit(m_decoder.get(), m_bytes.data(),
									  static_cast<unsigned long>(m_bytes.size()), &sampleRate, &channels) >= 0;
				}
				else
				{
					started = NeAACDecInit2(m_decoder.get(), m_stream.config.data(),
								  static_cast<unsigned long>(m_stream.config.size()), &sampleRate, &channels) == 0;
				}
				if (!started)
					throw AudioFileError("can't read " + path + ": not AAC audio the decoder takes");
			}

			bool readUnit(size_t index)
			{
				const Unit& unit = m_stream.units[index];
				m_bytes.resize(unit.size);
				return seekFile(m_file.get(), static_cast<int64_t>(unit.offset), SEEK_SET) &&
					std::fread(m_bytes.data(), 1, m_bytes.size(), m_file.get()) == m_bytes.size();
			}

			// The decoder's output for a block, which it keeps until the next call; null if the block can't be read.
			const float* decode(size_t index, NeAACDecFrameInfo& frame)
			{
				frame = {};
				if (!readUnit(index) || m_bytes.empty())
					return nullptr;
				return static_cast<const float*>(NeAACDecDecode(
					m_decoder.get(), &frame, m_bytes.data(), static_cast<unsigned long>(m_bytes.size())));
			}

			// A new decoder for the block m_unit, which has decoded the blocks before it.
			void restartDecoder()
			{
				openDecoder("the file");
				NeAACDecFrameInfo frame{};
				for (size_t i = m_unit - std::min(m_unit, m_prerollUnits); i < m_unit; ++i)
					decode(i, frame);
			}

			// Decodes the next block into the buffer, minus the frames still to be dropped. A block that doesn't
			// decode is silent, so that damage in one block doesn't cost the rest of the file.
			bool decodeNext()
			{
				if (m_unit >= m_stream.units.size())
					return false;
				if (m_unit % m_gridUnits == 0)
					restartDecoder();
				const auto channels = static_cast<size_t>(m_info.channels);
				NeAACDecFrameInfo frame{};
				const float* samples = decode(m_unit++, frame);
				m_buffer.assign(m_unitFrames * channels, 0.0F);
				if (samples != nullptr && frame.error == 0 && frame.channels == channels && frame.samples >= channels)
				{
					const size_t frames = std::min<size_t>(frame.samples / channels, m_unitFrames);
					for (size_t i = 0; i < frames; ++i)
						for (size_t c = 0; c < channels; ++c)
							m_buffer[(i * channels) + c] = samples[(i * channels) + m_order[c]];
				}
				m_bufferFrames = m_unitFrames;
				m_bufferPos = std::min(m_drop, m_bufferFrames);
				m_drop -= m_bufferPos;
				return true;
			}

			// Positions at the frame: from the grid's block before it, dropping what is decoded up to the frame.
			void resetTo(int64_t frame)
			{
				const auto streamFrame = static_cast<size_t>(frame + m_skip);
				const size_t target = streamFrame / m_unitFrames;
				m_unit = target - (target % m_gridUnits);
				m_drop = streamFrame - (m_unit * m_unitFrames);
				m_bufferFrames = 0;
				m_bufferPos = 0;
				m_position = frame;
			}

			File m_file;
			Stream m_stream;
			Decoder m_decoder;
			std::vector<uint8_t> m_bytes;
			std::vector<float> m_buffer; // the block decoded last, as sample frames
			ChannelOrder m_order;        // the decoder's channel of each one in the buffer
			size_t m_bufferFrames = 0;
			size_t m_bufferPos = 0;
			size_t m_unit = 0; // the next block to decode
			size_t m_unitFrames = 0;
			size_t m_prerollUnits = g_prerollUnits;
			size_t m_gridUnits = g_gridUnits;
			size_t m_drop = 0; // frames still to drop from the decoded blocks
			int64_t m_skip = 0;
			int64_t m_position = 0;
		};
	}

	bool looksLikeAac(std::FILE* file)
	{
		const bool found = isContainer(file) || adtsStart(file) >= 0;
		return seekFile(file, 0, SEEK_SET) && found;
	}

	std::unique_ptr<AudioFileReader> openAacReader(File file, const std::string& path)
	{
		try
		{
			if (!seekFile(file.get(), 0, SEEK_END))
				throw ParseError("the file can't be read");
			const int64_t size = tellFile(file.get());
			Stream stream = isContainer(file.get()) ? readMp4(file.get(), size) : readAdts(file.get(), size);
			if (stream.movie)
			{
				MovieAudio audio = std::move(*stream.movie);
				for (const Unit& unit : stream.units)
					audio.pieces.push_back({unit.offset, unit.size});
				audio.skip = stream.skip;
				audio.length = stream.length;
				return openMovieAudio(std::move(file), path, audio);
			}
			return std::make_unique<AacReader>(std::move(file), path, std::move(stream));
		}
		catch (const ParseError& error)
		{
			throw AudioFileError("can't read " + path + ": " + error.what());
		}
	}
}
