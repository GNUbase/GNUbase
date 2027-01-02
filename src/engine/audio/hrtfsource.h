// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "engine/audio/hrtf.h"
#include "engine/schema.h"

#include <memory>
#include <string>

// The Ambisonics decoder's head-related transfer functions (#190, reference manual pp. 858-861,
// docs/features/surround.md): the built-in set that Standard mode plays, or the measurements of a SOFA file that the
// user loaded, which File mode plays.
namespace gnubase::engine
{
	class CommandContext;
	class Engine;
}

namespace gnubase::engine::settings
{
	class Store;
}

namespace gnubase::engine
{
	// Reads a SOFA file (AES69, the format of measured head-related transfer functions) and makes the binaural
	// decoder's filters from it, as tools/hrtf makes them from a measured set: the measurements closest to the 26
	// directions of the decoder's grid, combined with max-rE weights into one filter per Ambisonics component and ear,
	// resampled to the project's sample rate and normalized to an average power of 1 over the sphere. All of that
	// happens off the audio thread, which only reads the filters a graph was built with.
	//
	// A file from outside is untrusted: its size, its number of measurements and its filter length are limited, and a
	// broken or truncated one is refused with a message instead of being played.
	class HrtfSource
	{
	public:
		// The user settings are the engine's; only the command thread reads them.
		explicit HrtfSource(const settings::Store& settings);
		~HrtfSource();
		HrtfSource(const HrtfSource&) = delete;
		HrtfSource& operator=(const HrtfSource&) = delete;

		// Registers hrtf.get and hrtf.set.
		void registerCommands(Engine& engine);
		// Command thread, after the user settings changed: reads the file the settings name, so that the graph that
		// follows finds its filters ready, and announces hrtf.changed with what hrtf.get gives, if context is given.
		void apply(CommandContext* context = nullptr);
		// Command thread, while a graph is built: the filters of an order at sampleRate, from the file the settings
		// name, or from the built-in set when the mode is standard or the file cannot be used.
		std::shared_ptr<const BinauralFilters> filters(int order, double sampleRate);
		// The mode, the file, whether the decoder plays the file's measurements, and why not.
		Json status() const;
		// Whether the settings name another mode or another file than the graph in play was built with. True once.
		bool takeChanged() noexcept;

	private:
		struct Impl;
		std::unique_ptr<Impl> m_impl;
	};
}
