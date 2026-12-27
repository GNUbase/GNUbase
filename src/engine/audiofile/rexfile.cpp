// SPDX-License-Identifier: GPL-3.0-or-later
#include "engine/audiofile/rexfile.h"

#include "engine/audiofile/audiofile.h"
#include "engine/audiofile/file.h"
#include "platform/text.h"

#include <velociloops.h>

#include <array>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <memory>
#include <type_traits>

namespace gnubase::engine
{
	namespace
	{
		// The format's own ticks: 15360 to a quarter note.
		constexpr time::Ticks g_ticksPerRexTick = time::g_ticksPerQuarter / 15360;
		constexpr int64_t g_maxFileBytes = 256LL << 20; // a loop has a few hundred kilobytes

		struct RexCloser
		{
			void operator()(VLFile file) const { vl_close(file); }
		};
		using RexFile = std::unique_ptr<std::remove_pointer_t<VLFile>, RexCloser>;

		// The loop's decoded slices in memory, as a file the previewer reads: the file the import writes for the
		// loop, without writing it.
		class LoopReader final : public AudioFileReader
		{
		public:
			explicit LoopReader(std::shared_ptr<const RexLoop> loop) : m_loop(std::move(loop))
			{
				m_info.sampleRate = m_loop->sampleRate;
				m_info.channels = m_loop->channels;
				m_info.frames =
					static_cast<time::Samples>(m_loop->samples.size() / static_cast<size_t>(m_loop->channels));
				m_info.format = AudioFormat::Wav;
				m_info.sampleFormat = SampleFormat::Float32;
			}

			size_t read(float* buffer, size_t frames) override
			{
				const auto channels = static_cast<size_t>(m_loop->channels);
				const auto total = static_cast<size_t>(m_info.frames);
				const size_t at = std::min(static_cast<size_t>(m_position), total);
				const size_t count = std::min(frames, total - at);
				if (count > 0)
					std::memcpy(buffer, m_loop->samples.data() + (at * channels), count * channels * sizeof(float));
				m_position += static_cast<time::Samples>(count);
				return count;
			}

		protected:
			bool seekTo(time::Samples frame) override
			{
				m_position = frame;
				return true;
			}

		private:
			std::shared_ptr<const RexLoop> m_loop;
			time::Samples m_position = 0;
		};

		void check(int32_t error, const std::string& path)
		{
			if (error < 0)
				throw AudioFileError("can't read " + path + ": " + vl_error_string(static_cast<VLError>(error)));
		}
	}

	bool isRexFile(const std::string& path)
	{
		const std::string extension = text::asciiLower(std::filesystem::u8path(path).extension().u8string());
		if (extension == ".rex" || extension == ".rcy")
			return true;
		const detail::File file = detail::openFile(path, "rb");
		std::array<char, 12> header{}; // an IFF catalogue of the type REX2
		return file && std::fread(header.data(), 1, header.size(), file.get()) == header.size() &&
			std::memcmp(header.data(), "CAT ", 4) == 0 && std::memcmp(header.data() + 8, "REX2", 4) == 0;
	}

	RexLoop readRexFile(const std::string& path)
	{
		// Read here, as the library's own file access doesn't take UTF-8 paths on Windows.
		const detail::File file = detail::openFile(path, "rb");
		if (!file || !detail::seekFile(file.get(), 0, SEEK_END))
			throw AudioFileError("can't open " + path + ": " + detail::lastError());
		const int64_t size = detail::tellFile(file.get());
		if (size < 0 || size > g_maxFileBytes || !detail::seekFile(file.get(), 0, SEEK_SET))
			throw AudioFileError("can't read " + path + ": not a REX file");
		std::vector<uint8_t> bytes(static_cast<size_t>(size));
		if (std::fread(bytes.data(), 1, bytes.size(), file.get()) != bytes.size())
			throw AudioFileError("can't read " + path + ": " + detail::lastError());

		VLError error = VL_OK;
		const RexFile rex(vl_open_from_memory(bytes.data(), bytes.size(), &error));
		check(error, path);
		VLFileInfo info{};
		check(rex ? vl_get_info(rex.get(), &info) : VL_ERROR_FILE_CORRUPT, path);
		if (info.slice_count <= 0 || info.ppq_length <= 0 || info.channels < 1 || info.channels > 2 ||
			info.sample_rate <= 0)
			throw AudioFileError("can't read " + path + ": the loop has no slices");

		RexLoop loop;
		loop.sampleRate = info.sample_rate;
		loop.channels = info.channels;
		loop.tempo = info.tempo > 0 ? info.tempo / 1000.0 : 0.0; // the loop's own playback tempo
		loop.length = info.ppq_length * g_ticksPerRexTick;
		const auto channels = static_cast<size_t>(info.channels);
		std::vector<float> left;
		std::vector<float> right;
		for (int32_t i = 0; i < info.slice_count; ++i)
		{
			VLSliceInfo slice{};
			check(vl_get_slice_info(rex.get(), i, &slice), path);
			const int32_t frames = vl_get_slice_frame_count(rex.get(), i);
			check(frames, path);
			if (frames == 0 || slice.ppq_pos < 0 || slice.ppq_pos >= info.ppq_length)
				continue;
			left.assign(static_cast<size_t>(frames), 0.0F);
			right.assign(static_cast<size_t>(frames), 0.0F);
			check(vl_decode_slice(rex.get(), i, left.data(), right.data(), 0, frames, nullptr), path);
			// REX2 files mark the slices that the user muted as selected and say that the selection is silent. A
			// slice that the library makes up for the audio before the first one counts as selected too.
			const bool silenced = info.silence_selected != 0 && (slice.flags & VL_SLICE_FLAG_SELECTED) != 0 &&
				(slice.flags & VL_SLICE_FLAG_SYNTHETIC) == 0;
			loop.slices.push_back(
				{slice.ppq_pos * g_ticksPerRexTick, static_cast<time::Samples>(loop.samples.size() / channels), frames,
					silenced || (slice.flags & VL_SLICE_FLAG_MUTED) != 0});
			for (size_t frame = 0; frame < left.size(); ++frame)
			{
				loop.samples.push_back(left[frame]);
				if (channels == 2)
					loop.samples.push_back(right[frame]);
			}
		}
		if (loop.slices.empty())
			throw AudioFileError("can't read " + path + ": the loop has no slices");
		return loop;
	}

	std::unique_ptr<AudioFileReader> rexLoopReader(std::shared_ptr<const RexLoop> loop)
	{
		return std::make_unique<LoopReader>(std::move(loop));
	}
}
