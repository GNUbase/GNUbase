// SPDX-License-Identifier: GPL-3.0-or-later
#include "engine/dsp/warp.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <iterator>
#include <numeric>
#include <stdexcept>
#include <utility>

namespace gnubase::engine::dsp
{
	namespace
	{
		constexpr size_t g_blockFrames = 1024;
		constexpr double g_fadeSeconds = 0.005; // the crossfade where the reader starts over while reading on

		// The segment of a map that key falls in: the index of its first point.
		template <typename Key> size_t segmentOf(const std::vector<WarpPoint>& map, double value, Key key)
		{
			const auto next = std::upper_bound(map.begin() + 1, map.end() - 1, value,
				[key](double v, const WarpPoint& point) { return v < point.*key; });
			return static_cast<size_t>(next - map.begin()) - 1;
		}

		double interpolate(
			const WarpPoint& a, const WarpPoint& b, double value, double WarpPoint::* from, double WarpPoint::* to)
		{
			const double span = b.*from - a.*from;
			if (span <= 0.0)
				return a.*to;
			return a.*to + ((value - a.*from) * (b.*to - a.*to) / span);
		}
	}

	double warpTarget(const std::vector<WarpPoint>& map, double source)
	{
		const size_t s = segmentOf(map, source, &WarpPoint::source);
		return interpolate(map[s], map[s + 1], source, &WarpPoint::source, &WarpPoint::target);
	}

	double warpSource(const std::vector<WarpPoint>& map, double target)
	{
		const size_t s = segmentOf(map, target, &WarpPoint::target);
		return interpolate(map[s], map[s + 1], target, &WarpPoint::target, &WarpPoint::source);
	}

	WarpReader::WarpReader(std::unique_ptr<AudioFileReader> source, std::vector<WarpPoint> map,
		const StretchAlgorithm& algorithm, const std::vector<PitchPoint>& pitch, time::Samples tail,
		const std::vector<FormantPoint>& formants, const std::vector<GainPoint>& gains)
		: m_source(std::move(source)), m_map(std::move(map)), m_baseFormant(algorithm.formantShift), m_gains(gains)
	{
		if (m_map.size() < 2)
			throw std::invalid_argument("a warp map needs two points at least");
		for (const PitchPoint& point : pitch)
			m_pitch.push_back({std::llround(point.target), point.semitones, point.glide});
		for (const FormantPoint& point : formants)
			m_formants.push_back({static_cast<double>(std::llround(point.target)), point.semitones});
		m_info = m_source->info();
		m_info.frames = std::max<time::Samples>(0, std::llround(m_map.back().target)) + tail;
		StretchSettings settings;
		settings.channels = m_info.channels;
		settings.sampleRate = m_info.sampleRate;
		settings.mode = StretchMode::RealTime;
		settings.preset = algorithm.preset;
		settings.spectral = algorithm.spectral;
		settings.formantShift = algorithm.formantShift;
		settings.preserveFormants = algorithm.preserveFormants;
		settings.maxBlockFrames = g_blockFrames;
		m_stretcher = std::make_unique<TimeStretcher>(settings);
		const auto channels = static_cast<size_t>(m_info.channels);
		m_interleaved.resize(g_blockFrames * channels);
		m_planar.assign(channels, std::vector<float>(g_blockFrames));
		for (std::vector<float>& channel : m_planar)
			m_pointers.push_back(channel.data());
		m_fade = std::max<size_t>(1, static_cast<size_t>(std::llround(g_fadeSeconds * m_info.sampleRate)));
		m_tail.resize(m_fade * channels);
		m_nextTail.resize(m_fade * channels);
		restart(0);
	}

	WarpReader::~WarpReader() = default;

	bool WarpReader::seekTo(time::Samples frame)
	{
		m_padded = false;
		restart(frame);
		return true;
	}

	double WarpReader::ratio(size_t segment) const
	{
		const WarpPoint& a = m_map[segment];
		const WarpPoint& b = m_map[segment + 1];
		return (b.target - a.target) / (b.source - a.source);
	}

	void WarpReader::restart(time::Samples frame)
	{
		(*m_stretcher).reset();
		const double source = warpSource(m_map, static_cast<double>(frame));
		m_stretcher->setRatio(ratio(segmentOf(m_map, source, &WarpPoint::source)));
		// The stretcher's latency depends on the pitch: it starts over at each pitch point, so that the latency it
		// drops is the one of the pitch it plays.
		const auto next = std::upper_bound(
			m_pitch.begin(), m_pitch.end(), frame, [](time::Samples at, const Shift& shift) { return at < shift.at; });
		m_nextPitch = static_cast<size_t>(next - m_pitch.begin());
		const auto stop = std::find_if(next, m_pitch.end(), [](const Shift& shift) { return !shift.glide; });
		m_restartAt = stop != m_pitch.end() ? std::min(stop->at, m_info.frames) : m_info.frames;
		const double semitones = next != m_pitch.begin() ? std::prev(next)->semitones : 0.0;
		// Its latency goes on changing with a pitch that glides from there: the run is in time at its middle pitch.
		const double glided = std::accumulate(
			next, stop, semitones, [](double sum, const Shift& shift) { return sum + shift.semitones; });
		m_stretcher->setPitch(glided / static_cast<double>(1 + std::distance(next, stop)), 0.0);
		m_input = std::llround(source) - static_cast<time::Samples>(m_stretcher->startPad());
		m_drop = m_stretcher->latency();
		m_stretcher->setPitch(semitones, 0.0);
		const auto nextFormant = std::upper_bound(m_formants.begin(), m_formants.end(), static_cast<double>(frame),
			[](double at, const FormantPoint& point) { return at < point.target; });
		const double formant = nextFormant != m_formants.begin() ? std::prev(nextFormant)->semitones : 0.0;
		m_stretcher->setFormantShift(m_baseFormant + formant);
		m_output = frame - static_cast<time::Samples>(m_drop);
		m_chunk = 0;
		m_position = frame;
		m_final = false;
		m_faded = m_fade;
		const StretchLimits limits = stretchLimits(m_stretcher->settings().preset, StretchMode::RealTime);
		for (size_t s = segmentOf(m_map, static_cast<double>(frame), &WarpPoint::target); s + 1 < m_map.size(); ++s)
			if (const double r = ratio(s); r > limits.maxRatio || r < limits.minRatio)
				if (const time::Samples end = std::llround(m_map[s + 1].target); end > frame)
				{
					m_restartAt = std::min(end, m_restartAt);
					break;
				}
	}

	void WarpReader::feed()
	{
		// A ratio takes effect on the input that the stretcher outputs next, which is its start pad behind the input
		// it takes: the ratio of each segment is set that much early. After the source's end a start pad of silence
		// follows, or the ratio of a segment that starts within the last start pad would never be set.
		const auto pad = static_cast<double>(m_stretcher->startPad());
		const double at = static_cast<double>(m_input) - pad;
		const size_t s = segmentOf(m_map, at, &WarpPoint::source);
		const WarpPoint& b = m_map[s + 1];
		m_stretcher->setRatio(ratio(s));
		// A pitch is heard from about a chunk after the next frame the stretcher puts out, as it resamples its output
		// (measured: docs/features/pitch-editing.md); the spectral presets shift the spectra, half a window ahead.
		const StretchPreset preset = m_stretcher->settings().preset;
		const bool spectral = preset == StretchPreset::Spectral || preset == StretchPreset::Smear;
		const auto heard = m_output + static_cast<time::Samples>(spectral ? m_stretcher->latency() : m_chunk);
		for (; m_nextPitch < m_pitch.size() && m_pitch[m_nextPitch].glide && m_pitch[m_nextPitch].at <= heard;
			++m_nextPitch)
			m_stretcher->setPitch(m_pitch[m_nextPitch].semitones, 0.0);
		size_t frames = std::clamp<size_t>(m_stretcher->inputRequired(), 1, g_blockFrames);
		if (at < b.source && s + 2 < m_map.size())
			frames = std::min(frames, static_cast<size_t>(std::ceil(b.source - at)));
		const auto channels = static_cast<size_t>(m_info.channels);
		size_t silent = 0; // frames before the source's start
		if (m_input < 0)
			silent = std::min(frames, static_cast<size_t>(-m_input));
		std::fill_n(m_interleaved.begin(), silent * channels, 0.0F);
		size_t got = silent;
		const time::Samples end = m_source->info().frames;
		if (const time::Samples from = m_input + static_cast<time::Samples>(silent); silent < frames && from < end)
		{
			if (m_sourceAt != from)
				m_source->seek(from);
			got += m_source->read(m_interleaved.data() + (silent * channels), frames - silent);
			m_sourceAt = m_input + static_cast<time::Samples>(got);
			m_padded = m_padded || m_source->padded() || (got < frames && m_sourceAt < end);
		}
		std::fill_n(
			m_interleaved.begin() + static_cast<std::ptrdiff_t>(got * channels), (frames - got) * channels, 0.0F);
		for (size_t f = 0; f < frames; ++f)
			for (size_t c = 0; c < channels; ++c)
				m_planar[c][f] = m_interleaved[(f * channels) + c];
		m_input += static_cast<time::Samples>(frames);
		m_final = m_input >= end + static_cast<time::Samples>(m_stretcher->startPad());
		m_stretcher->process(m_pointers.data(), frames, m_final);
	}

	size_t WarpReader::pull(float* buffer, size_t frames)
	{
		const auto channels = static_cast<size_t>(m_info.channels);
		size_t done = 0;
		while (done < frames)
		{
			const size_t available = m_stretcher->available();
			if (available == 0)
			{
				if (m_final)
					break;
				feed();
				if (const size_t made = m_stretcher->available(); made > 0)
					m_chunk = made;
				continue;
			}
			const time::Samples at = m_output;
			const size_t got =
				m_stretcher->retrieve(m_pointers.data(), std::min({available, g_blockFrames, m_drop + frames - done}));
			const size_t dropped = std::min(got, m_drop);
			m_drop -= dropped;
			m_output += static_cast<time::Samples>(got);
			for (size_t f = dropped; f < got; ++f)
				for (size_t c = 0; c < channels; ++c)
					buffer[((done + f - dropped) * channels) + c] = m_planar[c][f];
			applyGain(buffer + (done * channels), got - dropped, at + static_cast<time::Samples>(dropped));
			done += got - dropped;
		}
		return done;
	}

	void WarpReader::applyGain(float* buffer, size_t frames, time::Samples first) const
	{
		if (m_gains.empty())
			return;
		const auto channels = static_cast<size_t>(m_info.channels);
		size_t next =
			static_cast<size_t>(std::upper_bound(m_gains.begin(), m_gains.end(), static_cast<double>(first),
									[](double frame, const GainPoint& point) { return frame < point.target; }) -
				m_gains.begin());
		for (size_t f = 0; f < frames; ++f)
		{
			const auto frame = static_cast<double>(first + static_cast<time::Samples>(f));
			while (next < m_gains.size() && m_gains[next].target <= frame)
				++next;
			double gain = 1.0;
			if (next == 0)
			{
				gain = m_gains.front().gain;
			}
			else if (next >= m_gains.size())
			{
				gain = m_gains.back().gain;
			}
			else
			{
				const GainPoint& a = m_gains[next - 1];
				const GainPoint& b = m_gains[next];
				const double span = b.target - a.target;
				gain = span <= 0.0 ? b.gain
								   : a.gain + ((b.gain - a.gain) * std::clamp((frame - a.target) / span, 0.0, 1.0));
			}
			if (gain == 1.0)
				continue;
			const auto level = static_cast<float>(gain);
			for (size_t c = 0; c < channels; ++c)
				buffer[(f * channels) + c] *= level;
		}
	}

	void WarpReader::fadeIn(float* buffer, size_t frames)
	{
		const auto channels = static_cast<size_t>(m_info.channels);
		for (size_t f = 0; f < frames && m_faded < m_fade; ++f, ++m_faded)
		{
			const float in = (static_cast<float>(m_faded) + 0.5F) / static_cast<float>(m_fade);
			for (size_t c = 0; c < channels; ++c)
			{
				float& sample = buffer[(f * channels) + c];
				sample = (sample * in) + (m_tail[(m_faded * channels) + c] * (1.0F - in));
			}
		}
	}

	size_t WarpReader::read(float* buffer, size_t frames)
	{
		const auto channels = static_cast<size_t>(m_info.channels);
		size_t done = 0;
		while (done < frames && m_position < m_info.frames)
		{
			if (m_position >= m_restartAt)
			{
				// The ended run would play on with other audio than the new one starts with: its next frames fade out
				// over the new run's first, after the rest of a fade still going, and silence after the source's end.
				const size_t tail = pull(m_nextTail.data(), m_fade);
				std::fill(m_nextTail.begin() + static_cast<std::ptrdiff_t>(tail * channels), m_nextTail.end(), 0.0F);
				fadeIn(m_nextTail.data(), m_fade);
				m_tail.swap(m_nextTail);
				restart(m_position);
				m_faded = 0;
				continue;
			}
			const size_t wanted = std::min<size_t>(frames - done, static_cast<size_t>(m_restartAt - m_position));
			float* out = buffer + (done * channels);
			const size_t got = pull(out, wanted);
			fadeIn(out, got);
			done += got;
			m_position += static_cast<time::Samples>(got);
			if (got < wanted)
				break;
		}
		// The stretcher's output may end a little early: silence up to the length.
		const size_t rest = std::min<size_t>(frames - done, static_cast<size_t>(m_info.frames - m_position));
		std::fill_n(buffer + (done * channels), rest * channels, 0.0F);
		m_position += static_cast<time::Samples>(rest);
		return done + rest;
	}
}
