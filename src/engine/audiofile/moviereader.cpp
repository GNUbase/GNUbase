// SPDX-License-Identifier: GPL-3.0-or-later
#include "engine/audiofile/moviereader.h"

#include <dr_mp3.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <utility>

namespace gnubase::engine::detail
{
	namespace
	{
		// The pieces as one run of bytes.
		class PieceStream
		{
		public:
			PieceStream(File file, const std::vector<Piece>& pieces) : m_file(std::move(file))
			{
				for (const Piece& piece : pieces)
				{
					m_pieces.push_back({piece.offset, m_size});
					m_size += piece.size;
				}
			}

			uint64_t size() const { return m_size; }
			uint64_t position() const { return m_position; }
			void seek(uint64_t position) { m_position = std::min(position, m_size); }

			size_t read(void* buffer, size_t bytes)
			{
				size_t done = 0;
				while (done < bytes && m_position < m_size)
				{
					const auto next = std::upper_bound(m_pieces.begin(), m_pieces.end(), m_position,
						[](uint64_t position, const Start& piece) { return position < piece.start; });
					const Start& piece = *std::prev(next);
					const uint64_t end = next == m_pieces.end() ? m_size : next->start;
					const auto take = static_cast<size_t>(std::min<uint64_t>(bytes - done, end - m_position));
					if (!seekFile(
							m_file.get(), static_cast<int64_t>(piece.offset + (m_position - piece.start)), SEEK_SET))
						break;
					const size_t got = std::fread(static_cast<char*>(buffer) + done, 1, take, m_file.get());
					done += got;
					m_position += got;
					if (got != take)
						break;
				}
				return done;
			}

		private:
			struct Start
			{
				uint64_t offset = 0; // in the file
				uint64_t start = 0;  // in the audio
			};

			File m_file;
			std::vector<Start> m_pieces;
			uint64_t m_size = 0;
			uint64_t m_position = 0;
		};

		// The part of a track's frames, from first on, that its edit list or gapless tag says is the audio.
		struct Section
		{
			int64_t first = 0;
			int64_t frames = 0;
		};

		Section sectionOf(const MovieAudio& audio, double sampleRate, int64_t frames)
		{
			const int64_t first = audio.skip.known ? framesOf(audio.skip, sampleRate, frames) : 0;
			const int64_t left = frames - first;
			return {first, audio.length.known ? framesOf(audio.length, sampleRate, left) : left};
		}

		class PcmPieces final : public AudioFileReader
		{
		public:
			PcmPieces(File file, const std::string& path, const MovieAudio& audio)
				: m_stream(std::move(file), audio.pieces), m_audio(audio),
				  m_sampleBytes(static_cast<size_t>(audio.bits) / 8),
				  m_frameBytes(m_sampleBytes * static_cast<size_t>(std::max(audio.channels, 0)))
			{
				const bool known = audio.floating
					? audio.bits == 32 || audio.bits == 64
					: audio.bits == 8 || audio.bits == 16 || audio.bits == 24 || audio.bits == 32;
				if (!known || audio.channels < 1 || audio.channels > 64 || !(audio.sampleRate > 0.0))
					throw AudioFileError("can't read " + path + ": not a kind of PCM audio that is supported");
				const Section section =
					sectionOf(audio, audio.sampleRate, static_cast<int64_t>(m_stream.size() / m_frameBytes));
				m_first = section.first;
				m_info.format = AudioFormat::Wav;
				m_info.movie = true;
				if (audio.floating)
					m_info.sampleFormat = audio.bits == 64 ? SampleFormat::Float64 : SampleFormat::Float32;
				else if (audio.bits == 32)
					m_info.sampleFormat = SampleFormat::Int32;
				else
					m_info.sampleFormat = audio.bits == 24 ? SampleFormat::Int24 : SampleFormat::Int16;
				m_info.sampleRate = audio.sampleRate;
				m_info.channels = audio.channels;
				m_info.channelMask = audio.channelMask;
				m_info.frames = section.frames;
				if (m_info.frames == 0)
					throw AudioFileError("can't read " + path + ": no audio");
				seekTo(0);
			}

			size_t read(float* buffer, size_t frames) override
			{
				frames = std::min(frames, static_cast<size_t>(m_info.frames - m_position));
				m_bytes.resize(frames * m_frameBytes);
				const size_t got = m_stream.read(m_bytes.data(), m_bytes.size()) / m_frameBytes;
				const size_t samples = got * static_cast<size_t>(m_info.channels);
				for (size_t i = 0; i < samples; ++i)
					buffer[i] = sampleAt(m_bytes.data() + (i * m_sampleBytes));
				m_position += static_cast<time::Samples>(got);
				return got;
			}

		protected:
			bool seekTo(time::Samples frame) override
			{
				m_position = frame;
				m_stream.seek(static_cast<uint64_t>(m_first + frame) * m_frameBytes);
				return true;
			}

		private:
			float sampleAt(const uint8_t* bytes) const
			{
				uint64_t bits = 0; // the sample at the top, whatever its size
				for (size_t i = 0; i < m_sampleBytes; ++i)
					bits |= static_cast<uint64_t>(bytes[i])
						<< (m_audio.bigEndian ? 56U - (8U * i) : 64U - (8U * (m_sampleBytes - i)));
				if (m_audio.floating && m_sampleBytes == 8)
				{
					double value = 0.0;
					std::memcpy(&value, &bits, sizeof(value));
					return static_cast<float>(value);
				}
				if (m_audio.floating)
				{
					const auto word = static_cast<uint32_t>(bits >> 32U);
					float value = 0.0F;
					std::memcpy(&value, &word, sizeof(value));
					return value;
				}
				if (m_audio.isUnsigned)
					bits ^= uint64_t{1} << 63U;
				return static_cast<float>(static_cast<double>(static_cast<int32_t>(bits >> 32U)) / 2147483648.0);
			}

			PieceStream m_stream;
			MovieAudio m_audio;
			size_t m_sampleBytes;
			size_t m_frameBytes;
			time::Samples m_first = 0; // of the track's frames, the audio's first
			time::Samples m_position = 0;
			std::vector<uint8_t> m_bytes;
		};

		class Mp3Pieces final : public AudioFileReader
		{
		public:
			Mp3Pieces(File file, const std::string& path, const MovieAudio& audio)
				: m_stream(std::move(file), audio.pieces)
			{
				const auto read = [](void* self, void* buffer, size_t bytes)
				{ return static_cast<PieceStream*>(self)->read(buffer, bytes); };
				const auto seek = [](void* self, int offset, drmp3_seek_origin origin) -> drmp3_bool32
				{
					auto& stream = *static_cast<PieceStream*>(self);
					uint64_t base = 0;
					if (origin == DRMP3_SEEK_CUR)
						base = stream.position();
					else if (origin == DRMP3_SEEK_END)
						base = stream.size();
					const int64_t to = static_cast<int64_t>(base) + offset;
					if (to < 0 || static_cast<uint64_t>(to) > stream.size())
						return DRMP3_FALSE;
					stream.seek(static_cast<uint64_t>(to));
					return DRMP3_TRUE;
				};
				const auto tell = [](void* self, drmp3_int64* position) -> drmp3_bool32
				{
					*position = static_cast<drmp3_int64>(static_cast<PieceStream*>(self)->position());
					return DRMP3_TRUE;
				};
				if (drmp3_init(&m_mp3, read, seek, tell, nullptr, &m_stream, nullptr) == DRMP3_FALSE)
					throw AudioFileError("can't read " + path + ": not valid MP3 audio");
				m_info.format = AudioFormat::Mp3;
				m_info.movie = true;
				m_info.sampleRate = m_mp3.sampleRate;
				m_info.channels = static_cast<int>(m_mp3.channels);
				// The blocks start with the encoder's priming, which the edit list leaves out.
				const Section section =
					sectionOf(audio, m_info.sampleRate, static_cast<int64_t>(drmp3_get_pcm_frame_count(&m_mp3)));
				m_first = section.first;
				m_info.frames = section.frames;
				if (m_info.frames == 0 || !seekTo(0))
				{
					drmp3_uninit(&m_mp3);
					throw AudioFileError("can't read " + path + ": not valid MP3 audio");
				}
			}

			~Mp3Pieces() override { drmp3_uninit(&m_mp3); }
			Mp3Pieces(const Mp3Pieces&) = delete;
			Mp3Pieces& operator=(const Mp3Pieces&) = delete;

			size_t read(float* buffer, size_t frames) override
			{
				frames = std::min(frames, static_cast<size_t>(m_info.frames - m_position));
				const auto got = static_cast<size_t>(drmp3_read_pcm_frames_f32(&m_mp3, frames, buffer));
				m_position += static_cast<time::Samples>(got);
				return got;
			}

		protected:
			bool seekTo(time::Samples frame) override
			{
				m_position = frame;
				const time::Samples inBlocks = m_first + frame;
				return drmp3_seek_to_pcm_frame(&m_mp3, static_cast<drmp3_uint64>(inBlocks)) == DRMP3_TRUE;
			}

		private:
			PieceStream m_stream;
			drmp3 m_mp3{};
			time::Samples m_first = 0; // of the blocks' frames, the audio's first
			time::Samples m_position = 0;
		};

		uint32_t little(const uint8_t* bytes, int count)
		{
			uint32_t value = 0;
			for (int i = 0; i < count; ++i)
				value |= static_cast<uint32_t>(bytes[i]) << (8U * static_cast<uint32_t>(i));
			return value;
		}

		// An AVI file: RIFF chunks of an ID, a size and the content, in lists. The header list (hdrl) has a list (strl)
		// for each stream, with its kind (strh) and format (strf); the movie lists (movi) have the streams' data in
		// chunks named after the stream's number, such as 01wb for the second stream's audio. A file of more than 1 GB
		// has further RIFF lists (AVIX) with movie lists after the first.
		class AviParser
		{
		public:
			explicit AviParser(std::FILE* file) : m_file(file) {}

			MovieAudio parse(int64_t fileSize)
			{
				chunks(0, fileSize, 0);
				if (m_stream < 0)
					throw AudioFileError("no audio");
				return std::move(m_audio);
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
						if (!is("INFO", 8))
							chunks(content + 4, content + size, depth + 1);
					}
					else if (is("strh") && m_stream < 0 && size >= 4)
					{
						std::array<uint8_t, 4> kind{};
						if (readAt(content, kind.data(), kind.size()) && std::memcmp(kind.data(), "auds", 4) == 0)
							m_stream = m_streams;
					}
					else if (is("strf") && m_stream == m_streams)
					{
						format(content, size);
					}
					else if (m_stream >= 0 && header[0] == '0' + (m_stream / 10) &&
						header[1] == '0' + (m_stream % 10) && header[2] == 'w' && header[3] == 'b' && size > 0)
					{
						m_audio.pieces.push_back({static_cast<uint64_t>(content), static_cast<uint64_t>(size)});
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
					m_audio.channelMask = little(bytes.data() + 20, 4);
					tag = little(bytes.data() + 24, 2);
				}
				if (tag != 1 && tag != 3 && tag != 0x55)
					throw AudioFileError("its audio (format " + std::to_string(tag) + ") is neither PCM nor MP3");
				m_audio.mp3 = tag == 0x55;
				m_audio.floating = tag == 3;
				m_audio.channels = static_cast<int>(little(bytes.data() + 2, 2));
				m_audio.sampleRate = little(bytes.data() + 4, 4);
				m_audio.bits = static_cast<int>(little(bytes.data() + 14, 2));
				m_audio.isUnsigned = m_audio.bits == 8;
			}

			std::FILE* m_file;
			int m_streams = -1; // the number of the stream whose list is read
			int m_stream = -1;  // the first audio stream
			MovieAudio m_audio;
		};
	}

	int64_t framesOf(const Span& span, double sampleRate, int64_t limit)
	{
		if (span.scale == 0)
			return span.ticks >= static_cast<uint64_t>(limit) ? limit : static_cast<int64_t>(span.ticks);
		const double frames = static_cast<double>(span.ticks) * sampleRate / static_cast<double>(span.scale);
		if (!(frames < static_cast<double>(limit)))
			return limit;
		return std::min<int64_t>(static_cast<int64_t>(std::llround(frames)), limit);
	}

	std::unique_ptr<AudioFileReader> openMovieAudio(File file, const std::string& path, const MovieAudio& audio)
	{
		if (audio.pieces.empty())
			throw AudioFileError("can't read " + path + ": no audio");
		if (audio.mp3)
			return std::make_unique<Mp3Pieces>(std::move(file), path, audio);
		return std::make_unique<PcmPieces>(std::move(file), path, audio);
	}

	std::unique_ptr<AudioFileReader> openAviReader(File file, const std::string& path)
	{
		MovieAudio audio;
		try
		{
			if (!seekFile(file.get(), 0, SEEK_END))
				throw AudioFileError(lastError());
			audio = AviParser(file.get()).parse(tellFile(file.get()));
		}
		catch (const AudioFileError& error)
		{
			throw AudioFileError("can't read " + path + ": " + error.what());
		}
		return openMovieAudio(std::move(file), path, audio);
	}
}
