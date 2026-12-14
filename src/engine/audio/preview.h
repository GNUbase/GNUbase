// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "platform/rt/snapshotpublisher.h"

#include <atomic>
#include <cstdint>
#include <string>
#include <vector>

namespace gnubase::engine
{
	// What AudioEngine::renderPreview returns: the main mix, interleaved, at the project's sample rate.
	struct PreviewAudio
	{
		double sampleRate = 0.0;
		int channels = 0;
		std::vector<float> samples;
	};

	// A project's preview (reference manual pp. 132-133): a short stereo mixdown of the main mix, which the hub plays
	// without opening the project. The command thread hands the samples over; the audio thread mixes them under the
	// main mix on the device's first two outputs. docs/features/project-files.md describes it.
	class Preview
	{
	public:
		Preview();
		~Preview();
		Preview(const Preview&) = delete;
		Preview& operator=(const Preview&) = delete;
		Preview(Preview&&) = delete;
		Preview& operator=(Preview&&) = delete;

		// Command thread: plays samples (interleaved, channels channels) at sampleRate, and names the file they came
		// from. Replaces what played.
		void play(std::vector<float> samples, int channels, double sampleRate, std::string file);
		// Command thread: stops playing.
		void stop();
		// Command thread: whether a preview plays, and the file it came from (the last one, also once it ended).
		bool playing() const;
		const std::string& file() const { return m_states.latest().file; }
		// Command thread: whether the preview that played last ended since the last call.
		bool takeEnded();

		// Audio thread: adds the preview to the device's first two outputs, resampled from its rate to deviceRate.
		void process(float* const* outputs, int outputChannels, uint32_t frames, double deviceRate) noexcept;

	private:
		struct State
		{
			std::uint64_t serial = 0;
			std::vector<float> samples;
			int channels = 0;
			double sampleRate = 0.0;
			std::string file;
		};

		rt::SnapshotPublisher<State> m_states;
		std::uint64_t m_counter = 0;                // command thread: the serials handed out
		std::uint64_t m_announced = 0;              // command thread: the end announced last
		std::atomic<std::uint64_t> m_finished{0};   // audio thread: the serial that played to its end
		std::uint64_t m_serial = 0;                 // audio thread: the state it plays
		double m_position = 0.0;                    // audio thread: frames into the preview
	};
}
