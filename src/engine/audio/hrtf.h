// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <cstddef>
#include <memory>
#include <vector>

// The built-in head-related transfer functions for binaural decoding (#190, docs/features/surround.md, reference manual
// pp. 858-861): filters derived from the SADIE II Database (KU100 subject), whose measurements are under the Apache
// License 2.0 (docs/third-party.md).
namespace gnubase::engine
{
	// The Ambisonics components convolved with the filters of both ears. filters[(ear * components + component) * taps
	// + tap] is the tap of the left (0) or right (1) ear's filter for the ACN component, whose signals are in AmbiX
	// (ACN order, SN3D).
	struct BinauralFilters
	{
		size_t components = 0; // (order + 1)^2
		size_t taps = 0;
		std::vector<float> filters;
	};

	// The binaural decoder's delay lines, one graph's own so that a graph rebuilt while another plays never changes
	// the lines they read: two copies per component, so that the past taps read contiguously. A new graph reuses it
	// while its filters have the same components and taps, since different ones can have the same total size. Audio
	// thread only, except for its creation when the graph is built.
	struct BinauralState
	{
		std::vector<float> delay; // two taps per component
		size_t components = 0;
		size_t taps = 0;
		size_t position = 0;
	};

	// The built-in filters of an Ambisonics order (1 to 4), resampled to sampleRate from the file's 48 kHz; null if
	// order isn't 1 to 4 or the resource is missing. Computed off the audio thread and cached.
	std::shared_ptr<const BinauralFilters> binauralFilters(int order, double sampleRate);

	// Audio thread: puts one frame's Ambisonics components into the delay lines, which must be sized for the filters;
	// then binauralConvolve reads the filters at the frame's position, also while the speakers' decode plays, so
	// that the lines are filled when the Headphones switch glides in.
	void binauralPush(const BinauralFilters& filters, BinauralState& state, const float* components) noexcept;
	void binauralConvolve(
		const BinauralFilters& filters, const BinauralState& state, float& left, float& right) noexcept;
}
