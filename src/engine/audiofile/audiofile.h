// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "engine/time/tempomap.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

// Reading and writing audio files. Opening, reading and writing do file I/O, so none of this runs on audio threads;
// the disk threads stream through it. Paths are UTF-8 on every platform.
namespace gnubase::engine
{
	enum class AudioFormat : uint8_t
	{
		Wav, // also RF64 and Wave64
		Aiff,
		Flac,
		OggVorbis,
		Mp3,
		Aac, // in an M4A or MP4 container, or as an ADTS stream
	};

	// How samples are stored. Lossy formats decode to Float32.
	enum class SampleFormat : uint8_t
	{
		Int16,
		Int24,
		Int32,
		Float32,
		Float64, // WAV only
	};

	// The bits a sample takes in the format.
	constexpr int bitsOf(SampleFormat format)
	{
		switch (format)
		{
		case SampleFormat::Int16:
			return 16;
		case SampleFormat::Int24:
			return 24;
		case SampleFormat::Float64:
			return 64;
		default:
			return 32;
		}
	}

	// The Broadcast Wave description chunk ("bext", EBU Tech 3285).
	struct BroadcastInfo
	{
		std::string description;         // up to 256 characters
		std::string originator;          // up to 32 characters
		std::string originatorReference; // up to 32 characters
		std::string originationDate;     // yyyy-mm-dd
		std::string originationTime;     // hh:mm:ss
		uint64_t timeReference = 0;      // the first sample's position, in samples since midnight
	};

	// The text that Wave and AIFF files carry (reference manual p. 1615): in a Wave file's LIST INFO chunk as ICMT,
	// IART and ISRC, in an AIFF file as its NAME, AUTH and ANNO chunks. Empty strings are left out.
	struct FileText
	{
		std::string description;
		std::string author;
		std::string reference;
	};

	// A marker in an audio file, or with a length a region, in the file's sample frames.
	struct FileMarker
	{
		time::Samples position = 0;
		time::Samples length = 0;
		std::string name;
	};

	// The tags of MP3 (ID3v2) and Ogg Vorbis files (comments). Empty strings are left out.
	struct FileTags
	{
		std::string title;
		std::string artist;
		std::string album;
		std::string year;
		std::string genre;
		std::string track; // the number, or "3/12"
		std::string comment;
	};

	struct AudioFileInfo
	{
		AudioFormat format = AudioFormat::Wav;
		SampleFormat sampleFormat = SampleFormat::Float32;
		double sampleRate = 48000.0;
		int channels = 2;
		time::Samples frames = 0;
		std::optional<BroadcastInfo> broadcast; // WAV files with a bext chunk
		uint32_t channelMask = 0; // WAVEFORMATEXTENSIBLE speaker bits, in ascending bit order; 0 when unspecified
		// The speaker bits of the channels as read gives them; a zero entry is unassigned. Absent when no layout is
		// known.
		std::optional<std::array<uint32_t, 8>> channelSpeakers;
		bool movie = false; // PCM or MP3 audio of a video file: an import writes it into a file of its own (#479)
	};

	class AudioFileError : public std::runtime_error
	{
	public:
		using std::runtime_error::runtime_error;
	};

	// A write that would make the file larger than its format can address: AIFF and, with Rf64::Never, WAV at 4 GB.
	// The file stays as it was before the write.
	class AudioFileFull : public AudioFileError
	{
	public:
		using AudioFileError::AudioFileError;
	};

	namespace detail
	{
		// For tests: the size in bytes that AIFF and WAV without RF64 may reach instead of 4 GB, or 0 for 4 GB.
		void setFileSizeLimit(uint64_t bytes);
	}

	// The audio files GNUbase wrote, so that project.newFiles never takes a file that something else made for a new
	// one. AudioFileWriter notes each file that it completes; whatever else writes one, such as a copy, notes it here.
	// A file is known by itself, not by its name, so it stays known when it is renamed. A note from before the project
	// was last saved or opened is an older one (ageWrittenFiles).
	void noteWrittenFile(const std::filesystem::path& file);

	// Whether file was noted and hasn't changed since, and the note isn't an older one unless takeOlder. Forgets the
	// note of the unchanged file either way, so that it is true once per file written.
	bool takeWrittenFile(const std::filesystem::path& file, bool takeOlder = false);

	// Forgets the note of file if it is an older one, as for a file that is used where it is.
	void forgetOlderWrittenFile(const std::filesystem::path& file);

	// Makes every note an older one, as the project is saved or opened: a job or a take may still bring its file in.
	void ageWrittenFiles();

	// Reads an audio file as 32-bit float sample frames with the channels interleaved. The channels of Ogg Vorbis and
	// AAC files come in WAVE's order, as the channel formats have it, not in the codec's (#3117). Those of the other
	// formats, and of files whose speakers aren't known, come as they are stored.
	class AudioFileReader
	{
	public:
		// Recognizes WAV, RF64, Wave64, AIFF, FLAC, Ogg Vorbis, MP3 and AAC (M4A, MP4 and ADTS) by their content,
		// whatever the file is called, and AAC, PCM and MP3 audio in MOV, MP4 and AVI files. Throws AudioFileError.
		static std::unique_ptr<AudioFileReader> open(const std::string& path);

		virtual ~AudioFileReader() = default;
		AudioFileReader(const AudioFileReader&) = delete;
		AudioFileReader& operator=(const AudioFileReader&) = delete;

		const AudioFileInfo& info() const { return m_info; }

		// Reads up to frames sample frames into buffer (room for frames * channels floats) and returns how many it
		// read: fewer only at the end of the file.
		virtual size_t read(float* buffer, size_t frames) = 0;

		// Whether the audio read since the last seek has silence in place of what couldn't be read: read() pads a
		// source that ended before its length, and plays an AAC block whose bytes it can't read as silence.
		virtual bool padded() const { return false; }

		// Reading continues at frame, from 0 up to the number of frames. Throws AudioFileError.
		void seek(time::Samples frame);

	protected:
		AudioFileReader() = default;
		virtual bool seekTo(time::Samples frame) = 0;

		AudioFileInfo m_info;
	};

	// WAV: RF64 when the file outgrows the 4 GB that plain WAV can address, always, or never: then a write that would
	// pass 4 GB throws AudioFileFull.
	enum class Rf64 : uint8_t
	{
		Auto,
		Always,
		Never,
	};

	struct WriteOptions
	{
		AudioFormat format = AudioFormat::Wav;
		SampleFormat sampleFormat = SampleFormat::Int24;
		double sampleRate = 48000.0;
		int channels = 2;
		Rf64 rf64 = Rf64::Auto;                 // WAV only
		std::optional<BroadcastInfo> broadcast; // WAV only
		std::optional<FileText> text;           // WAV and AIFF
		std::vector<FileMarker> markers;        // WAV only: its cue chunk, with the names and lengths in a LIST chunk
		std::string ixml;                       // WAV and AIFF: the iXML chunk's document; empty for none
		// WAV: the axml and chna chunks of an ADM Broadcast Wave file (engine/audio/admdocument.h); empty for none.
		std::string axml;
		std::string chna;
		bool waveExtensible = true;   // WAV: use extensible headers for more than two channels
		int flacCompression = 5;      // FLAC: 0 (fastest) to 8 (most compression)
		int mp3BitRate = 128;         // MP3: kbit/s, constant, one that MP3 has at the sample rate
		bool mp3HighQuality = false;  // MP3: the encoder's slower, better mode
		int oggQuality = 3;           // Ogg Vorbis: -1 (smallest) to 10 (best), the bit rate varies
		std::optional<FileTags> tags; // MP3 and Ogg Vorbis
		// Ogg Vorbis: for each channel written, the channel of its layout that it is; empty if the layout is Vorbis's
		// own. A comment in the file says it where Vorbis's order doesn't, so that reading it gives the layout's order.
		std::vector<int> channelOrder;
	};

	// Throws AudioFileError, which says why, if AudioFileWriter can't write files with these options.
	void checkWriteOptions(const WriteOptions& options);

	// Writes an audio file from 32-bit float sample frames with the channels interleaved. Integer formats round and
	// clip to their range. The lossy formats ignore sampleFormat.
	class AudioFileWriter
	{
	public:
		// WAV in every sample format, AIFF in the integer ones, FLAC in 16 and 24 bits, MP3 with one or two channels
		// and Ogg Vorbis with up to eight, which write takes in Vorbis's speaker order and AudioFileReader gives in
		// WAVE's. Throws AudioFileError.
		static std::unique_ptr<AudioFileWriter> create(const std::string& path, const WriteOptions& options);

		// Closes the file if close wasn't called, ignoring errors.
		virtual ~AudioFileWriter() = default;
		AudioFileWriter(const AudioFileWriter&) = delete;
		AudioFileWriter& operator=(const AudioFileWriter&) = delete;

		// Throws AudioFileError.
		virtual void write(const float* buffer, size_t frames) = 0;

		// Completes the file. Throws AudioFileError.
		virtual void close() = 0;

	protected:
		AudioFileWriter() = default;
	};
}
