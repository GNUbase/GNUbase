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

	// The built-in filters of an Ambisonics order (1 to 4), resampled to sampleRate from the file's 48 kHz; null if
	// order isn't 1 to 4 or the resource is missing. Computed off the audio thread and cached.
	std::shared_ptr<const BinauralFilters> binauralFilters(int order, double sampleRate);
}
