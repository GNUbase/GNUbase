// SPDX-License-Identifier: GPL-3.0-or-later
#include "engine/audiofile/aacreader.h"
#include "engine/audiofile/audiofile.h"
#include "engine/audiofile/channelorder.h"
#include "engine/audiofile/file.h"
#include "engine/audiofile/moviereader.h"

#include <dr_flac.h>
#include <dr_mp3.h>
#include <dr_wav.h>
#define OV_EXCLUDE_STATIC_CALLBACKS
#include <vorbis/vorbisfile.h>

#include <algorithm>
#include <array>
#include <charconv>
#include <cstdint>
#include <cstring>
#include <optional>
#include <string_view>
#include <utility>
#include <vector>

namespace gnubase::engine
{
	namespace
	{
		// File callbacks for the dr_libs decoders. Their seek origins are 0, 1 and 2 like SEEK_SET, SEEK_CUR and
		// SEEK_END, but each library has its own enum type.
		std::FILE* fileOf(void* userData)
		{
			return static_cast<std::FILE*>(userData);
		}

		size_t readFile(void* userData, void* buffer, size_t bytes)
		{
			return std::fread(buffer, 1, bytes, fileOf(userData));
		}

		int whence(int origin)
		{
			if (origin == 0)
				return SEEK_SET;
			return origin == 1 ? SEEK_CUR : SEEK_END;
		}

		template <typename Origin> uint32_t seekFile(void* userData, int offset, Origin origin)
		{
			return detail::seekFile(fileOf(userData), offset, whence(static_cast<int>(origin))) ? 1 : 0;
		}

		template <typename Position> uint32_t tellFile(void* userData, Position* position)
		{
			*position = detail::tellFile(fileOf(userData));
			return *position >= 0 ? 1 : 0;
		}

		SampleFormat integerFormat(int bits)
		{
			if (bits <= 16)
				return SampleFormat::Int16;
			return bits <= 24 ? SampleFormat::Int24 : SampleFormat::Int32;
		}

		// A fixed-size bext text field, which need not end with a null character.
		std::string field(const char* text, size_t size)
		{
			return {text, strnlen(text, size)};
		}

		std::string text(const char* value)
		{
			return value != nullptr ? std::string(value) : std::string();
		}

		// The speakers of an AIFF file's CHAN chunk (Apple's channel layout, big-endian): a layout tag, a bitmap of
		// WAVEFORMATEXTENSIBLE's speaker bits for the tag UseChannelBitmap, and with UseChannelDescriptions one 20-byte
		// description per channel, its label first. Labels 1 to 18 are the speakers of those bits in their order,
		// 33 and 34 the rear surrounds; other labels leave a channel unassigned. Of the other tags, the common ones
		// up to 7.1. A bitmap with fewer bits than channels leaves the trailing channels unassigned; absent when a
		// bitmap has more, or the descriptions or the tag another channel count.
		std::optional<std::array<uint32_t, 8>> aiffSpeakers(const uint8_t* data, size_t size, int channels)
		{
			const auto word = [data](size_t at)
			{
				return (static_cast<uint32_t>(data[at]) << 24U) | (static_cast<uint32_t>(data[at + 1]) << 16U) |
					(static_cast<uint32_t>(data[at + 2]) << 8U) | static_cast<uint32_t>(data[at + 3]);
			};
			const auto speaker = [](uint32_t label) -> uint32_t
			{
				if (label >= 1 && label <= 18)
					return 1U << (label - 1);
				if (label == 33 || label == 34)
					return label == 33 ? 0x10U : 0x20U;
				return 0;
			};
			if (size < 12 || channels < 1)
				return std::nullopt;
			std::array<uint32_t, 8> speakers{};
			const uint32_t tag = word(0);
			if (tag == 0x10000) // UseChannelBitmap: the speakers in their bits' order
			{
				const uint32_t bitmap = word(4);
				size_t channel = 0;
				for (uint32_t bit = 1; bit != 0; bit <<= 1)
					if ((bitmap & bit) != 0)
					{
						if (channel < speakers.size())
							speakers[channel] = bit;
						++channel;
					}
				return channel <= static_cast<size_t>(channels) ? std::optional(speakers) : std::nullopt;
			}
			std::array<uint32_t, 8> labels{};
			size_t count = 0;
			if (tag == 0) // UseChannelDescriptions
			{
				count = word(8);
				if (count != static_cast<size_t>(channels) || size < 12 + (count * 20))
					return std::nullopt;
				for (size_t channel = 0; channel < std::min(count, labels.size()); ++channel)
					labels[channel] = word(12 + (channel * 20));
			}
			else
			{
				// The layout tag's high half names the layout, its low half the number of channels. Labels: L 1, R 2,
				// C 3, LFE 4, Ls 5, Rs 6, Lc 7, Rc 8, Cs 9, Rls 33, Rrs 34.
				struct Layout
				{
					uint32_t tag;
					std::array<uint32_t, 8> labels;
				};
				constexpr std::array<Layout, 15> layouts{{
					{(100U << 16U) | 1U, {3, 0, 0, 0, 0, 0, 0, 0}},
					{(101U << 16U) | 2U, {1, 2, 0, 0, 0, 0, 0, 0}},
					{(108U << 16U) | 4U, {1, 2, 5, 6, 0, 0, 0, 0}},
					{(113U << 16U) | 3U, {1, 2, 3, 0, 0, 0, 0, 0}},
					{(115U << 16U) | 4U, {1, 2, 3, 9, 0, 0, 0, 0}},
					{(117U << 16U) | 5U, {1, 2, 3, 5, 6, 0, 0, 0}},
					{(118U << 16U) | 5U, {1, 2, 5, 6, 3, 0, 0, 0}},
					{(119U << 16U) | 5U, {1, 3, 2, 5, 6, 0, 0, 0}},
					{(120U << 16U) | 5U, {3, 1, 2, 5, 6, 0, 0, 0}},
					{(121U << 16U) | 6U, {1, 2, 3, 4, 5, 6, 0, 0}},
					{(122U << 16U) | 6U, {1, 2, 5, 6, 3, 4, 0, 0}},
					{(123U << 16U) | 6U, {1, 3, 2, 5, 6, 4, 0, 0}},
					{(124U << 16U) | 6U, {3, 1, 2, 5, 6, 4, 0, 0}},
					{(126U << 16U) | 8U, {1, 2, 3, 4, 5, 6, 7, 8}},
					{(128U << 16U) | 8U, {1, 2, 3, 4, 5, 6, 33, 34}},
				}};
				const Layout* found = nullptr;
				for (const Layout& layout : layouts)
					if (layout.tag == tag)
						found = &layout;
				count = tag & 0xffffU;
				if (found == nullptr || count != static_cast<size_t>(channels))
					return std::nullopt;
				labels = found->labels;
			}
			for (size_t channel = 0; channel < std::min(count, speakers.size()); ++channel)
				speakers[channel] = speaker(labels[channel]);
			return speakers;
		}

		class WavReader final : public AudioFileReader
		{
		public:
			WavReader(detail::File file, const std::string& path) : m_file(std::move(file))
			{
				// With the metadata, and an AIFF file's CHAN chunk, which dr_wav's metadata leaves out.
				if (drwav_init_ex(&m_wav, readFile, seekFile<drwav_seek_origin>, tellFile<drwav_int64>, keepLayout,
						m_file.get(), &m_layout, DRWAV_WITH_METADATA, nullptr) == DRWAV_FALSE)
					throw AudioFileError("can't read " + path + ": not a valid WAV or AIFF file");
				m_open = true;
				m_info.format = m_wav.container == drwav_container_aiff ? AudioFormat::Aiff : AudioFormat::Wav;
				if (m_wav.translatedFormatTag == DR_WAVE_FORMAT_IEEE_FLOAT)
					m_info.sampleFormat = m_wav.bitsPerSample == 64 ? SampleFormat::Float64 : SampleFormat::Float32;
				else
					m_info.sampleFormat = integerFormat(m_wav.bitsPerSample);
				m_info.sampleRate = m_wav.sampleRate;
				m_info.channels = m_wav.channels;
				m_info.frames = static_cast<time::Samples>(m_wav.totalPCMFrameCount);
				if (m_wav.fmt.formatTag == DR_WAVE_FORMAT_EXTENSIBLE)
					m_info.channelMask = m_wav.fmt.channelMask;
				for (drwav_uint32 i = 0; i < m_wav.metadataCount; ++i)
					if (m_wav.pMetadata[i].type == drwav_metadata_type_bext)
					{
						const drwav_bext& bext = m_wav.pMetadata[i].data.bext;
						m_info.broadcast = BroadcastInfo{text(bext.pDescription), text(bext.pOriginatorName),
							text(bext.pOriginatorReference), field(bext.pOriginationDate, sizeof bext.pOriginationDate),
							field(bext.pOriginationTime, sizeof bext.pOriginationTime), bext.timeReference};
					}
				if (!m_layout.empty())
					m_info.channelSpeakers = aiffSpeakers(m_layout.data(), m_layout.size(), m_info.channels);
			}

			~WavReader() override
			{
				if (m_open)
					drwav_uninit(&m_wav);
			}

			WavReader(const WavReader&) = delete;
			WavReader& operator=(const WavReader&) = delete;

			size_t read(float* buffer, size_t frames) override
			{
				return static_cast<size_t>(drwav_read_pcm_frames_f32(&m_wav, frames, buffer));
			}

		protected:
			bool seekTo(time::Samples frame) override
			{
				return drwav_seek_to_pcm_frame(&m_wav, static_cast<drwav_uint64>(frame)) == DRWAV_TRUE;
			}

		private:
			static drwav_uint64 keepLayout(void* layout, drwav_read_proc onRead, drwav_seek_proc /*onSeek*/, void* file,
				const drwav_chunk_header* header, drwav_container container, const drwav_fmt* /*fmt*/)
			{
				if (container != drwav_container_aiff || std::memcmp(header->id.fourcc, "CHAN", 4) != 0 ||
					header->sizeInBytes > 4096)
					return 0;
				auto& bytes = *static_cast<std::vector<uint8_t>*>(layout);
				bytes.resize(static_cast<size_t>(header->sizeInBytes));
				bytes.resize(onRead(file, bytes.data(), bytes.size()));
				return bytes.size();
			}

			detail::File m_file;
			drwav m_wav{};
			bool m_open = false;
			std::vector<uint8_t> m_layout; // an AIFF file's CHAN chunk
		};

		class FlacReader final : public AudioFileReader
		{
		public:
			FlacReader(detail::File file, const std::string& path) : m_file(std::move(file))
			{
				m_flac = drflac_open_with_metadata([](void* source, void* buffer, size_t bytes)
					{ return readFile(static_cast<FlacReader*>(source)->m_file.get(), buffer, bytes); },
					[](void* source, int offset, drflac_seek_origin origin)
					{ return seekFile(static_cast<FlacReader*>(source)->m_file.get(), offset, origin); },
					[](void* source, drflac_int64* position)
					{ return tellFile(static_cast<FlacReader*>(source)->m_file.get(), position); },
					[](void* source, drflac_metadata* metadata)
					{
						if (metadata->type != DRFLAC_METADATA_BLOCK_TYPE_VORBIS_COMMENT)
							return;
						drflac_vorbis_comment_iterator iterator;
						drflac_init_vorbis_comment_iterator(&iterator, metadata->data.vorbis_comment.commentCount,
							metadata->data.vorbis_comment.pComments);
						drflac_uint32 length = 0;
						while (const char* comment = drflac_next_vorbis_comment(&iterator, &length))
						{
							constexpr std::string_view key = "WAVEFORMATEXTENSIBLE_CHANNEL_MASK=";
							std::string_view field(comment, length);
							if (field.size() < key.size() ||
								!std::equal(key.begin(), key.end(), field.begin(),
									[](char expected, char actual)
									{
										return expected ==
											(actual >= 'a' && actual <= 'z' ? actual - 'a' + 'A' : actual);
									}))
								continue;
							field.remove_prefix(key.size());
							if (field.substr(0, 2) == "0x" || field.substr(0, 2) == "0X")
								field.remove_prefix(2);
							uint32_t mask = 0;
							const auto [end, error] =
								std::from_chars(field.data(), field.data() + field.size(), mask, 16);
							if (error == std::errc() && end == field.data() + field.size())
							{
								static_cast<FlacReader*>(source)->m_info.channelMask = mask;
								static_cast<FlacReader*>(source)->m_channelMaskPresent = true;
							}
						}
					},
					this, nullptr);
				if (m_flac == nullptr)
					throw AudioFileError("can't read " + path + ": not a valid FLAC file");
				m_info.format = AudioFormat::Flac;
				m_info.sampleFormat = integerFormat(m_flac->bitsPerSample);
				m_info.sampleRate = m_flac->sampleRate;
				m_info.channels = m_flac->channels;
				// RFC 9639, 9.1.3: default assignments; a valid mask can leave trailing channels unassigned.
				constexpr std::array<uint32_t, 8> masks{4, 3, 7, 0x33, 0x37, 0x3f, 0x70f, 0x63f};
				if (m_info.channels >= 1 && m_info.channels <= 8)
				{
					uint32_t mask = masks[static_cast<size_t>(m_info.channels - 1)];
					int assigned = 0;
					for (uint32_t bits = m_info.channelMask; bits != 0; bits &= bits - 1)
						++assigned;
					if (m_channelMaskPresent && assigned <= m_info.channels)
						mask = m_info.channelMask;
					std::array<uint32_t, 8> speakers{};
					size_t channel = 0;
					for (uint32_t bit = 1; bit != 0 && channel < speakers.size(); bit <<= 1)
						if ((mask & bit) != 0)
							speakers[channel++] = bit;
					m_info.channelSpeakers = speakers;
				}
				if (m_flac->totalPCMFrameCount == 0)
				{
					// STREAMINFO doesn't know, as in a recording cut short by a crash (#581): count what decodes, which
					// seeking needs too.
					m_flac->totalPCMFrameCount = drflac_read_pcm_frames_f32(m_flac, UINT64_MAX, nullptr);
					drflac_seek_to_pcm_frame(m_flac, 0);
				}
				m_info.frames = static_cast<time::Samples>(m_flac->totalPCMFrameCount);
			}

			~FlacReader() override { drflac_close(m_flac); }

			FlacReader(const FlacReader&) = delete;
			FlacReader& operator=(const FlacReader&) = delete;

			size_t read(float* buffer, size_t frames) override
			{
				return static_cast<size_t>(drflac_read_pcm_frames_f32(m_flac, frames, buffer));
			}

		protected:
			bool seekTo(time::Samples frame) override
			{
				return drflac_seek_to_pcm_frame(m_flac, static_cast<drflac_uint64>(frame)) == DRFLAC_TRUE;
			}

		private:
			detail::File m_file;
			drflac* m_flac = nullptr;
			bool m_channelMaskPresent = false;
		};

		class Mp3Reader final : public AudioFileReader
		{
		public:
			Mp3Reader(detail::File file, const std::string& path) : m_file(std::move(file))
			{
				if (drmp3_init(&m_mp3, readFile, seekFile<drmp3_seek_origin>, tellFile<drmp3_int64>, nullptr,
						m_file.get(), nullptr) == DRMP3_FALSE)
					throw AudioFileError("can't read " + path + ": not a valid MP3 file");
				m_open = true;
				m_info.format = AudioFormat::Mp3;
				m_info.sampleRate = m_mp3.sampleRate;
				m_info.channels = static_cast<int>(m_mp3.channels);
				// Counting decodes the whole file once; then reading starts again from the beginning.
				m_info.frames = static_cast<time::Samples>(drmp3_get_pcm_frame_count(&m_mp3));
				if (drmp3_seek_to_pcm_frame(&m_mp3, 0) == DRMP3_FALSE)
					throw AudioFileError("can't read " + path + ": not a valid MP3 file");
			}

			~Mp3Reader() override
			{
				if (m_open)
					drmp3_uninit(&m_mp3);
			}

			Mp3Reader(const Mp3Reader&) = delete;
			Mp3Reader& operator=(const Mp3Reader&) = delete;

			size_t read(float* buffer, size_t frames) override
			{
				return static_cast<size_t>(drmp3_read_pcm_frames_f32(&m_mp3, frames, buffer));
			}

		protected:
			bool seekTo(time::Samples frame) override
			{
				return drmp3_seek_to_pcm_frame(&m_mp3, static_cast<drmp3_uint64>(frame)) == DRMP3_TRUE;
			}

		private:
			detail::File m_file;
			drmp3 m_mp3{};
			bool m_open = false;
		};

		class VorbisReader final : public AudioFileReader
		{
		public:
			VorbisReader(detail::File file, const std::string& path) : m_file(std::move(file))
			{
				ov_callbacks callbacks{};
				callbacks.read_func = [](void* buffer, size_t size, size_t count, void* source)
				{ return std::fread(buffer, size, count, fileOf(source)); };
				callbacks.seek_func = [](void* source, ogg_int64_t offset, int origin)
				{ return detail::seekFile(fileOf(source), offset, origin) ? 0 : -1; };
				callbacks.tell_func = [](void* source)
				{ return static_cast<long>(detail::tellFile(fileOf(source))); }; // NOLINT(google-runtime-int): its type
				if (ov_open_callbacks(m_file.get(), &m_vorbis, nullptr, 0, callbacks) != 0)
					throw AudioFileError("can't read " + path + ": not a valid Ogg Vorbis file");
				const vorbis_info& info = *ov_info(&m_vorbis, 0);
				m_info.format = AudioFormat::OggVorbis;
				m_info.sampleRate = static_cast<double>(info.rate);
				m_info.channels = info.channels;
				// A file can chain streams: they are read up to one with other channels or another sample rate.
				for (; m_streams < ov_streams(&m_vorbis); ++m_streams)
				{
					const vorbis_info& next = *ov_info(&m_vorbis, m_streams);
					if (next.channels != info.channels || next.rate != info.rate)
						break;
					m_info.frames += ov_pcm_total(&m_vorbis, m_streams);
				}
				// Opening a chained file whose first stream has a single page of audio leaves the position at its end.
				if (ov_streams(&m_vorbis) > 1)
					(void)ov_pcm_seek(&m_vorbis, 0);
				// The channels in WAVE's order (#3117): GNUbase's own files say theirs if Vorbis doesn't have the
				// layout. Its speakers are then unknown here, as those of a WAV export of the layout are.
				const auto channels = static_cast<size_t>(info.channels);
				m_order = detail::sameOrder(channels);
				const char* const comment =
					vorbis_comment_query(ov_comment(&m_vorbis, 0), detail::g_channelOrderComment, 0);
				if (const auto own = detail::parseChannelOrder(comment != nullptr ? comment : "", channels))
				{
					m_order = *own;
				}
				else if (const auto speakers = detail::vorbisSpeakers(info.channels))
				{
					m_order = detail::waveOrder(*speakers, channels);
					m_info.channelSpeakers = detail::inOrder(*speakers, m_order);
				}
			}

			~VorbisReader() override { ov_clear(&m_vorbis); }

			VorbisReader(const VorbisReader&) = delete;
			VorbisReader& operator=(const VorbisReader&) = delete;

			size_t read(float* buffer, size_t frames) override
			{
				const auto channels = static_cast<size_t>(m_info.channels);
				// In a damaged file the position can be wrong: past the end, or behind when the last stream ends.
				frames = std::min(
					frames, static_cast<size_t>(std::max<time::Samples>(m_info.frames - ov_pcm_tell(&m_vorbis), 0)));
				size_t done = 0;
				while (done < frames)
				{
					float** planar = nullptr;
					int link = 0;
					const long got = ov_read_float(&m_vorbis, &planar, // NOLINT(google-runtime-int): its type
						static_cast<int>(std::min<size_t>(frames - done, 4096)), &link);
					if (got == OV_HOLE)
						continue;                      // damaged data was skipped
					if (got <= 0 || link >= m_streams) // a stream after the ones read may have fewer channels
						break;
					const auto count = static_cast<size_t>(got);
					for (size_t c = 0; c < channels; ++c)
						for (size_t i = 0; i < count; ++i)
							buffer[((done + i) * channels) + c] = planar[m_order[c]][i];
					done += count;
				}
				return done;
			}

		protected:
			bool seekTo(time::Samples frame) override { return ov_pcm_seek(&m_vorbis, frame) == 0; }

		private:
			detail::File m_file;
			OggVorbis_File m_vorbis{};
			int m_streams = 0; // the chained streams that are read
			detail::ChannelOrder m_order;
		};
	}

	std::unique_ptr<AudioFileReader> AudioFileReader::open(const std::string& path)
	{
		detail::File file = detail::openFile(path, "rb");
		if (!file)
			throw AudioFileError("can't open " + path + ": " + detail::lastError());
		std::array<unsigned char, 12> magic{};
		const size_t size = std::fread(magic.data(), 1, magic.size(), file.get());
		if (!detail::seekFile(file.get(), 0, SEEK_SET))
			throw AudioFileError("can't read " + path + ": " + detail::lastError());
		const auto is = [&magic, size](const char* id) { return size >= 4 && std::memcmp(magic.data(), id, 4) == 0; };

		if (is("RIFF") && size == magic.size() && std::memcmp(magic.data() + 8, "AVI ", 4) == 0)
			return detail::openAviReader(std::move(file), path);
		if (is("RIFF") || is("RF64") || is("BW64") || is("riff") || is("FORM"))
			return std::make_unique<WavReader>(std::move(file), path);
		if (is("fLaC"))
			return std::make_unique<FlacReader>(std::move(file), path);
		if (is("OggS"))
			return std::make_unique<VorbisReader>(std::move(file), path);
		if (detail::looksLikeAac(file.get()))
			return detail::openAacReader(std::move(file), path);
		// MP3: an ID3 tag, or straight away an MPEG audio frame header, which starts with 11 set bits.
		if ((size >= 3 && std::memcmp(magic.data(), "ID3", 3) == 0) ||
			(size >= 2 && magic[0] == 0xff && (magic[1] & 0xe0) == 0xe0))
			return std::make_unique<Mp3Reader>(std::move(file), path);
		throw AudioFileError("can't read " + path + ": not a supported audio file");
	}

	void AudioFileReader::seek(time::Samples frame)
	{
		if (frame < 0 || frame > m_info.frames)
			throw AudioFileError(
				"can't seek to frame " + std::to_string(frame) + " of " + std::to_string(m_info.frames));
		if (!seekTo(frame))
			throw AudioFileError("seeking to frame " + std::to_string(frame) + " failed");
	}
}
