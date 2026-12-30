// SPDX-License-Identifier: GPL-3.0-or-later
#include "engine/processors/sampler.h"

#include "engine/audiofile/audiofile.h"
#include "engine/dsp/delay.h"
#include "engine/dsp/dsp.h"
#include "engine/dsp/timestretch.h"
#include "engine/processors/builtin.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <exception>
#include <filesystem>
#include <future>
#include <map>
#include <mutex>

namespace gnubase::engine::processors
{
	namespace
	{
		constexpr double g_pi = 3.14159265358979323846;

		// Catmull-Rom between y1 and y2 at t (0 to 1): exactly y1 at 0, so a sample played at its own pitch comes out
		// unchanged.
		double hermite(double y0, double y1, double y2, double y3, double t)
		{
			const double c1 = 0.5 * (y2 - y0);
			const double c2 = y0 - (2.5 * y1) + (2.0 * y2) - (0.5 * y3);
			const double c3 = (0.5 * (y3 - y0)) + (1.5 * (y1 - y2));
			return (((((c3 * t) + c2) * t) + c1) * t) + y1;
		}

		// The Blackman window's half, from its middle (1) at 0 to its end (0) at g_windowSteps, and once more its end
		// for the interpolation there.
		constexpr size_t g_windowSteps = 1024;
		std::array<double, g_windowSteps + 2> blackman() noexcept
		{
			std::array<double, g_windowSteps + 2> window{};
			for (size_t i = 0; i <= g_windowSteps; ++i)
			{
				const double x = g_pi * static_cast<double>(i) / static_cast<double>(g_windowSteps);
				window[i] = 0.42 + (0.5 * std::cos(x)) + (0.08 * std::cos(2.0 * x));
			}
			window[g_windowSteps + 1] = window[g_windowSteps];
			return window;
		}
		const std::array<double, g_windowSteps + 2> g_window = blackman();

		// The quality's windowed sinc (reference manual p. 718) at position i + t (t from 0 to 1) from the frames
		// around it, half on each side, low-passed at cutoff, a share of the sample's Nyquist frequency, so that
		// playing it faster doesn't alias. Its weights are normalized, so it passes DC unchanged.
		template <typename At> double sinc(const At& at, int64_t i, double t, int half, double cutoff) noexcept
		{
			// sin(angle * d) for the distances d from the position, t + half - 1 down to t - half, by rotation.
			const double angle = g_pi * cutoff;
			const double turnCos = std::cos(angle);
			const double turnSin = std::sin(angle);
			double d = t + static_cast<double>(half - 1);
			double s = std::sin(angle * d);
			double c = std::cos(angle * d);
			double sum = 0.0;
			double weights = 0.0;
			for (int k = 1 - half; k <= half; ++k)
			{
				const double x = std::abs(d) * static_cast<double>(g_windowSteps) / static_cast<double>(half);
				const auto step = static_cast<size_t>(x);
				const double window =
					g_window[step] + ((x - static_cast<double>(step)) * (g_window[step + 1] - g_window[step]));
				const double weight = (d == 0.0 ? 1.0 : s / (angle * d)) * window;
				sum += weight * at(i + k);
				weights += weight;
				const double next = (s * turnCos) - (c * turnSin);
				c = (c * turnCos) + (s * turnSin);
				s = next;
				d -= 1.0;
			}
			return weights != 0.0 ? sum / weights : 0.0;
		}

		// Vintage (p. 718): an early sampler's 12 bits at 26 040 Hz, which a turntable sped up from 33 1/3 rpm to 45
		// or 78 rpm while it was recorded leaves the record's sound fewer frames of.
		constexpr double g_vintageRate = 26040.0;
		constexpr std::array<double, 3> g_turntableSpeeds = {1.0, 45.0 / (100.0 / 3.0), 78.0 / (100.0 / 3.0)};

		double milliseconds(double ms, double sampleRate)
		{
			return std::max(ms, 0.0) * sampleRate / 1000.0;
		}

		// How long a voice that a monophonic note takes over fades out.
		constexpr double g_takeOverMs = 5.0;

		// A deterministic hash to [0, 1), for the LFOs' random waveforms and phases: the same project and input give
		// the same output on any number of threads.
		double hash01(uint64_t x)
		{
			x += 0x9E3779B97F4A7C15ULL;
			x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9ULL;
			x = (x ^ (x >> 27)) * 0x94D049BB133111EBULL;
			x ^= x >> 31;
			return static_cast<double>(x >> 11) * (1.0 / 9007199254740992.0);
		}

		// The sampler's parameter defaults, by id.
		const std::vector<double>& parameterDefaults()
		{
			static const std::vector<double> defaults = []
			{
				std::vector<double> values(g_samplerTrimEnd + 1, 0.0);
				if (const BuiltinInfo* info = findBuiltin("sampler"))
					for (const ParameterInfo& parameter : info->parameters)
						if (parameter.id < values.size())
							values[parameter.id] = parameter.defaultValue;
				return values;
			}();
			return defaults;
		}

		double parameterDefault(uint32_t id)
		{
			const std::vector<double>& defaults = parameterDefaults();
			return id < defaults.size() ? defaults[id] : 0.0;
		}

		double valueOr(const std::map<uint32_t, double>& values, uint32_t id)
		{
			const auto found = values.find(id);
			return found != values.end() ? found->second : parameterDefault(id);
		}

		// One envelope's shape from the channel's parameter values (pp. 722-727): its node count, sustain node and
		// nodes, times in seconds clamped to rise, levels 0 to 1. The amp envelope's first four nodes are its attack,
		// sustain and release nodes, which the Attack, Decay, Sustain and Release parameters set (p. 726).
		EnvelopeShape envelopeShape(const std::map<uint32_t, double>& values, int envelope)
		{
			EnvelopeShape shape;
			const bool amp = envelope == AmpEnvelope;
			int count = static_cast<int>(std::lround(valueOr(values, envelopeNodeCount(envelope))));
			// The amp envelope's first four nodes are its attack, sustain and release nodes (p. 726), which the
			// Attack, Decay, Sustain and Release parameters set; render builds them from the parameters.
			count = std::clamp(count, amp ? 4 : 1, g_samplerEnvelopeNodes);
			shape.sustain = static_cast<int>(std::lround(valueOr(values, envelopeSustainNode(envelope))));
			shape.sustain = std::clamp(shape.sustain, 0, count - 1);
			double lastTime = 0.0;
			for (int node = 0; node < count; ++node)
			{
				double time = std::clamp(valueOr(values, envelopeNodeTime(envelope, node)), 0.0, 100.0);
				time = std::max(time, lastTime);
				lastTime = time;
				const double level = std::clamp(valueOr(values, envelopeNodeLevel(envelope, node)), 0.0, 1.0);
				shape.nodes.push_back({time, level});
			}
			return shape;
		}

		Modulations modulationsFrom(const std::map<uint32_t, double>& values)
		{
			Modulations modulations;
			for (int envelope = 0; envelope < 3; ++envelope)
				modulations.envelopes[envelope] = envelopeShape(values, envelope);
			modulations.trimStart = std::clamp(valueOr(values, g_samplerTrimStart), 0.0, 1.0);
			modulations.trimEnd = std::clamp(valueOr(values, g_samplerTrimEnd), modulations.trimStart, 1.0);
			// The manual slice markers, sorted and without duplicates, as the sampler cuts the sample (p. 720).
			const int markers = std::clamp(
				static_cast<int>(std::lround(valueOr(values, g_samplerSliceMarkerCount))), 0, g_samplerMaxSliceMarkers);
			for (int index = 0; index < markers; ++index)
				modulations.sliceMarkers.push_back(std::clamp(valueOr(values, samplerSliceMarker(index)), 0.0, 1.0));
			std::sort(modulations.sliceMarkers.begin(), modulations.sliceMarkers.end());
			modulations.sliceMarkers.erase(std::unique(modulations.sliceMarkers.begin(), modulations.sliceMarkers.end(),
											   [](double x, double y) { return std::abs(x - y) <= 1e-9; }),
				modulations.sliceMarkers.end());
			return modulations;
		}

		bool same(const Modulations& a, const Modulations& b)
		{
			if (a.trimStart != b.trimStart || a.trimEnd != b.trimEnd || a.sliceMarkers.size() != b.sliceMarkers.size())
				return false;
			for (size_t marker = 0; marker < a.sliceMarkers.size(); ++marker)
				if (a.sliceMarkers[marker] != b.sliceMarkers[marker])
					return false;
			for (int envelope = 0; envelope < 3; ++envelope)
			{
				const EnvelopeShape& x = a.envelopes[envelope];
				const EnvelopeShape& y = b.envelopes[envelope];
				if (x.sustain != y.sustain || x.nodes.size() != y.nodes.size())
					return false;
				for (size_t node = 0; node < x.nodes.size(); ++node)
					if (x.nodes[node].time != y.nodes[node].time || x.nodes[node].level != y.nodes[node].level)
						return false;
			}
			return true;
		}

		std::shared_ptr<const Sample> emptySample(SampleStatus status)
		{
			auto sample = std::make_shared<Sample>();
			sample->status = status;
			return sample;
		}

		std::shared_ptr<const Sample> loadSample(const std::string& path)
		{
			auto sample = std::make_shared<Sample>();
			try
			{
				const std::unique_ptr<AudioFileReader> reader = AudioFileReader::open(path);
				const AudioFileInfo& info = reader->info();
				const auto channels = static_cast<size_t>(std::max(info.channels, 1));
				const auto framesInFile = static_cast<size_t>(std::max<int64_t>(info.frames, 0));
				std::vector<float> interleaved(framesInFile * channels);
				const size_t frames = reader->read(interleaved.data(), framesInFile);
				sample->sampleRate = info.sampleRate;
				sample->left.resize(frames);
				if (channels > 1)
					sample->right.resize(frames);
				for (size_t i = 0; i < frames; ++i)
				{
					sample->left[i] = interleaved[i * channels];
					if (channels > 1)
						sample->right[i] = interleaved[(i * channels) + 1];
				}
				if (frames < framesInFile || reader->padded())
					sample->status = SampleStatus::Unreadable;
			}
			catch (const std::exception&)
			{
				// A file that is damaged plays nothing, and a render fails instead of writing silence.
				return emptySample(SampleStatus::Unreadable);
			}
			return sample;
		}
	}

	namespace
	{
		// The stretcher's algorithm for a warp mode (p. 718). Music is the mixed-material preset of the faster engine;
		// the other modes use the finer one, the only engine that shifts formants. Rubber Band has no separate
		// resolution or vocal setting, so Spectral, Spectral HD and Spectral Vocal share its best preset, and Solo
		// takes the one with the single short window, which costs a fraction of the CPU.
		dsp::StretchPreset warpPreset(int mode)
		{
			switch (mode)
			{
			case 0:
				return dsp::StretchPreset::Mix;
			case 1:
				return dsp::StretchPreset::Efficient;
			default:
				return dsp::StretchPreset::Quality;
			}
		}
	}

	std::shared_ptr<const Sample> stretchedSample(const Sample& source, const WarpStyle& style)
	{
		std::vector<std::vector<float>> input;
		input.push_back(source.left);
		if (!source.right.empty())
			input.push_back(source.right);
		dsp::StretchSettings settings;
		settings.channels = static_cast<int>(input.size());
		settings.sampleRate = source.sampleRate;
		settings.mode = dsp::StretchMode::Offline;
		settings.preset = warpPreset(style.mode);
		settings.ratio = style.ratio;
		settings.formantShift = style.mode == 0 ? 0.0 : style.formant;
		const std::vector<std::vector<float>> output = dsp::stretch(input, settings);
		auto sample = std::make_shared<Sample>();
		sample->sampleRate = source.sampleRate;
		if (!output.empty())
			sample->left = output[0];
		if (output.size() > 1)
			sample->right = output[1];
		return sample;
	}

	SamplePlayer::SamplePlayer(size_t slots) : m_played(slots)
	{
		for (std::atomic<uint8_t>& played : m_played)
			played.store(0, std::memory_order_relaxed);
	}

	void SamplePlayer::notePlayed(size_t slot) noexcept
	{
		if (slot < m_played.size())
			m_played[slot].store(1, std::memory_order_release);
	}

	std::vector<size_t> SamplePlayer::takePlayed()
	{
		std::vector<size_t> slots;
		for (size_t slot = 0; slot < m_played.size(); ++slot)
			if (m_played[slot].exchange(0, std::memory_order_acquire) != 0)
				slots.push_back(slot);
		return slots;
	}

	std::shared_ptr<const Sample> sharedSample(const std::string& path)
	{
		namespace fs = std::filesystem;
		struct Cached
		{
			fs::file_time_type written;
			uintmax_t size = 0;
			std::weak_ptr<const Sample> sample;
			std::shared_future<std::shared_ptr<const Sample>> reading; // valid while the file is read
		};
		// The file is read without the lock, so that reading a long one (the sample loader's thread) holds up no one
		// who asks for another (sampler.normalize). Who asks for a file while it is read waits for that read, so that
		// it isn't read twice (#1180).
		static std::mutex mutex;
		static std::map<std::string, Cached> cache;
		std::error_code error;
		const fs::path file = fs::u8path(path);
		const fs::file_time_type written = fs::last_write_time(file, error);
		const uintmax_t size = error ? 0 : fs::file_size(file, error);
		if (error)
			return emptySample(SampleStatus::Missing);
		std::promise<std::shared_ptr<const Sample>> promise;
		{
			std::unique_lock lock(mutex);
			for (auto entry = cache.begin(); entry != cache.end();)
				entry = entry->second.sample.expired() && !entry->second.reading.valid() ? cache.erase(entry)
																						 : std::next(entry);
			const auto found = cache.find(path);
			if (found != cache.end() && found->second.written == written && found->second.size == size)
			{
				// Only a sample that read counts: one whose read failed is read again, so that an export recovers
				// once the drive answers (#3222).
				if (std::shared_ptr<const Sample> sample = found->second.sample.lock();
					sample != nullptr && sample->status == SampleStatus::Loaded)
					return sample;
				if (found->second.reading.valid())
				{
					const std::shared_future<std::shared_ptr<const Sample>> reading = found->second.reading;
					lock.unlock();
					return reading.get();
				}
			}
			cache[path] = {written, size, {}, promise.get_future().share()};
		}
		std::shared_ptr<const Sample> sample;
		try
		{
			sample = loadSample(path);
		}
		catch (...)
		{
			// Those who wait get the error too, and the next one to ask reads the file again.
			promise.set_exception(std::current_exception());
			const std::scoped_lock lock(mutex);
			cache.erase(path);
			throw;
		}
		promise.set_value(sample);
		const std::scoped_lock lock(mutex);
		cache[path] = {written, size, sample, {}};
		return sample;
	}

	Sampler::Sampler()
		: SamplePlayer(1),
		  m_sample(std::make_unique<const PlayedSample>(PlayedSample{std::make_shared<const Sample>(), 0, 0})),
		  m_modulations(std::make_unique<const std::shared_ptr<const Modulations>>(
			  std::make_shared<const Modulations>(modulationsFrom({}))))
	{
		if (const BuiltinInfo* info = findBuiltin("sampler"))
			for (const ParameterInfo& parameter : info->parameters)
				if (parameter.id < m_values.size())
					m_values.at(parameter.id) = parameter.defaultValue;
	}

	void Sampler::setSample(std::shared_ptr<const Sample> sample)
	{
		if (m_source != sample)
		{
			m_source = std::move(sample);
			++m_sourceSerial;
		}
		publishPlayed();
	}

	void Sampler::setModulationValues(const std::map<uint32_t, double>& values, double tempo)
	{
		auto modulations = std::make_shared<Modulations>(modulationsFrom(values));
		if (!same(*m_modulations.latest(), *modulations))
			m_modulations.publish(std::make_unique<const std::shared_ptr<const Modulations>>(std::move(modulations)));
		m_warp = warpStyle(values, tempo);
		publishPlayed();
	}

	WarpStyle Sampler::warpStyle(const std::map<uint32_t, double>& values, double tempo) noexcept
	{
		WarpStyle style;
		if (valueOr(values, Warp) < 0.5)
			return style;
		const double ratio = valueOr(values, WarpSync) >= 0.5 ? valueOr(values, WarpTempo) / std::max(tempo, 1e-9)
															  : 100.0 / std::max(valueOr(values, WarpSpeed), 1e-9);
		style.ratio = std::clamp(ratio, dsp::g_minStretchRatio, dsp::g_maxStretchRatio);
		style.mode = std::clamp(static_cast<int>(std::lround(valueOr(values, WarpMode))), 0, 4);
		// Music has no formant settings (p. 719).
		style.formant = style.mode == 0 ? 0.0 : std::clamp(valueOr(values, WarpFormant), -24.0, 24.0);
		return style;
	}

	void Sampler::publishPlayed()
	{
		if (!m_source)
			return;
		const WarpStyle style = m_warp;
		const bool same = m_published && m_publishedSource == m_source;
		if (same && style.sameAs(m_publishedStyle))
			return;
		const bool warp = m_source->frames() > 0 && !style.plain();
		if (warp && m_warps != nullptr)
		{
			// Off the command thread (#1122): keep playing the last sample until the stretch is ready. With none of
			// this source yet, play the source as it is meanwhile; the voices keep their place when it replaces it.
			if (std::shared_ptr<const Sample> ready = m_warps->result(m_source.get(), style))
			{
				publishPlayedSample(std::move(ready), style);
				return;
			}
			if (!same)
				publishPlayedSample(m_source, WarpStyle());
			m_warps->request(m_source, style);
			return;
		}
		if (warp)
		{
			// No worker: stretch here, as tests that don't hold a stretch do. A file the stretcher can't take plays
			// as it is, rather than failing the graph rebuild that asked.
			try
			{
				publishPlayedSample(stretchedSample(*m_source, style), style);
			}
			catch (const std::exception&)
			{
				publishPlayedSample(m_source, style);
			}
			return;
		}
		publishPlayedSample(m_source, style);
	}

	void Sampler::publishWarpedSample()
	{
		publishPlayed();
	}

	std::optional<std::pair<const Sample*, WarpStyle>> Sampler::pendingWarp() const
	{
		if (m_source == nullptr || m_warps == nullptr || m_source->frames() == 0 || m_warp.plain())
			return std::nullopt;
		if (m_published && m_publishedSource == m_source && m_warp.sameAs(m_publishedStyle))
			return std::nullopt;
		return std::make_pair(m_source.get(), m_warp);
	}

	void Sampler::publishPlayedSample(std::shared_ptr<const Sample> played, const WarpStyle& style)
	{
		m_publishedSource = m_source;
		m_publishedStyle = style;
		m_published = true;
		m_sample.publish(
			std::make_unique<const PlayedSample>(PlayedSample{std::move(played), m_sourceSerial, ++m_generation}));
	}

	void Sampler::collect()
	{
		m_sample.collect();
		m_modulations.collect();
	}

	void Sampler::prepare(double sampleRate, uint32_t maxFrames)
	{
		m_sampleRate = sampleRate;
		m_frameMod.resize(maxFrames);
	}

	void Sampler::reset() noexcept
	{
		for (Voice& voice : m_voices)
			voice.active = false;
		m_heldSince.fill(0);
		m_bend = 0.0;
		m_wheel = 0.0;
		for (Lfo& lfo : m_lfo)
			lfo.phase = 0.0;
		m_lastNote = -1;
		m_playing = nullptr;
		m_current = nullptr;
	}

	int Sampler::activeVoices() const
	{
		return static_cast<int>(
			std::count_if(m_voices.begin(), m_voices.end(), [](const Voice& voice) { return voice.active; }));
	}

	void Sampler::setParameter(uint32_t id, double value) noexcept
	{
		if (id < m_values.size())
			m_values[id] = value;
	}

	// Starts a note on a free voice, or else on the oldest, gliding from the key from (none if negative).
	void Sampler::start(uint8_t channel, uint8_t note, uint16_t velocity, double from) noexcept
	{
		Voice* const first = m_voices.data();
		Voice* const last = first + m_voices.size();
		Voice* chosen = std::find_if(first, last, [](const Voice& v) { return !v.active; });
		if (chosen == last)
			chosen =
				std::min_element(first, last, [](const Voice& a, const Voice& b) { return a.started < b.started; });
		Voice& voice = *chosen;
		const auto frames = static_cast<double>(m_trim.frames);
		const double start = std::clamp(m_values[Start], 0.0, 1.0) * frames;
		const double end = std::clamp(m_values[End], 0.0, 1.0) * frames;
		voice = {};
		voice.active = true;
		voice.held = true;
		voice.note = note;
		voice.channel = channel;
		voice.started = ++m_notes;
		voice.from = start;
		voice.to = end;
		if (m_values[PlaybackMode] >= 0.5)
		{
			// The slice the note plays (p. 720): its boundaries are shares of the sample, like Start and End.
			std::array<double, g_samplerMaxSlices + 1> boundaries{};
			const int count = sliceBoundaries(boundaries);
			const int index = static_cast<int>(note) - static_cast<int>(std::lround(m_values[RootKey]));
			if (index >= 0 && index < count)
			{
				voice.slice = true;
				voice.from = boundaries[static_cast<size_t>(index)] * frames;
				voice.to = boundaries[static_cast<size_t>(index) + 1] * frames;
			}
		}
		glide(voice, from);
		m_lastNote = note;
		voice.position = voice.from;
		voice.amplitude = velocity / 65535.0;
		voice.stage = Stage::Attack;
		voice.filter = filterFor(voice, 0.0);
		voice.modTick = g_samplerModFrames; // the first frame updates the pitch and cutoff modulation
	}

	void Sampler::release(Voice& voice) noexcept
	{
		voice.held = false;
		if (m_values[OneShot] >= 0.5 || voice.stage == Stage::Release)
			return;
		voice.stage = Stage::Release;
		// The envelopes continue with the stages after their sustain node (p. 724); while a note is held, Sustain
		// mode holds at its sustain node, so they go on from there.
		for (EnvRun& run : voice.env)
			run.released = true;
	}

	// Ends a voice quickly but without a click, also a one-shot one: the envelope ends it once its level is 0.
	void Sampler::fadeOut(Voice& voice) const noexcept
	{
		voice.held = false;
		voice.stage = Stage::Release;
		voice.fading = true;
		voice.env[AmpEnvelope].released = true;
		voice.releaseStep =
			voice.env[AmpEnvelope].level / std::max(std::round(milliseconds(g_takeOverMs, m_sampleRate)), 1.0);
	}

	// Monophonic mode: the voice that plays the note, the one started last that isn't released.
	Sampler::Voice* Sampler::monophonicVoice() noexcept
	{
		Voice* playing = nullptr;
		for (Voice& voice : m_voices)
			if (voice.active && voice.stage != Stage::Release &&
				(playing == nullptr || voice.started > playing->started))
				playing = &voice;
		return playing;
	}

	// Where a new note's pitch glides from (reference manual p. 721): the key of the note played last, also while it
	// glides, or once nothing sounds of the one started last; with Fingered only from a note still held, so that only
	// legato notes glide. Negative: no glide.
	double Sampler::glideFrom() const noexcept
	{
		if (m_values[Glide] <= 0.0)
			return -1.0;
		const Voice* latest = nullptr;
		const Voice* held = nullptr;
		for (const Voice& voice : m_voices)
		{
			if (!voice.active)
				continue;
			if (latest == nullptr || voice.started > latest->started)
				latest = &voice;
			if (voice.held && voice.stage != Stage::Release && (held == nullptr || voice.started > held->started))
				held = &voice;
		}
		if (m_values[Fingered] >= 0.5)
			return held != nullptr ? held->key : -1.0;
		return latest != nullptr ? latest->key : m_lastNote;
	}

	// Lets the voice's pitch glide from the key from to its note in the glide time, or sets it at once.
	void Sampler::glide(Voice& voice, double from) const noexcept
	{
		voice.key = voice.note;
		voice.glide = 0.0;
		if (from < 0.0 || voice.slice || m_values[Glide] <= 0.0)
			return;
		voice.glide = std::abs(voice.key - from) / std::max(milliseconds(m_values[Glide], m_sampleRate), 1.0);
		voice.key = from;
	}

	// The slices of the sample that runs (p. 720): equal parts, a grid at the sample's tempo, or the manual markers.
	int Sampler::sliceBoundaries(std::array<double, g_samplerMaxSlices + 1>& boundaries) const noexcept
	{
		const double seconds = m_playing != nullptr && m_playing->sampleRate > 0.0
			? static_cast<double>(m_trim.frames) / m_playing->sampleRate
			: 0.0;
		const auto& notes = dsp::Delay::noteValues();
		const int grid =
			std::clamp(static_cast<int>(std::lround(m_values[Grid])), 0, static_cast<int>(notes.size()) - 1);
		const int markers = m_current != nullptr ? static_cast<int>(m_current->sliceMarkers.size()) : 0;
		return samplerSliceBoundaries(static_cast<int>(std::lround(m_values[SliceMode])),
			static_cast<int>(std::lround(m_values[Slices])), notes[static_cast<size_t>(grid)].quarters,
			m_values[SampleTempo], m_current != nullptr ? m_current->sliceMarkers.data() : nullptr, markers,
			m_values[Start], m_values[End], seconds, boundaries.data());
	}

	void Sampler::noteOn(uint8_t channel, uint8_t note, uint16_t velocity) noexcept
	{
		if (velocity == 0)
		{
			noteOff(channel, note);
			return;
		}
		if (note >= m_heldSince.size())
			return;
		const bool slices = m_values[PlaybackMode] >= 0.5;
		const auto root = static_cast<int>(std::round(m_values[RootKey]));
		if (slices)
		{
			std::array<double, g_samplerMaxSlices + 1> boundaries{};
			const int count = sliceBoundaries(boundaries);
			if (note < root || note - root >= count)
				return;
		}
		else if (note < std::round(m_values[KeyLow]) || note > std::round(m_values[KeyHigh]))
		{
			return;
		}
		notePlayed(0);
		if (m_trim.frames == 0)
			return;

		// A note retriggers the LFOs (p. 729): each note, or the first one while no other key is held.
		const bool firstNote =
			std::none_of(m_heldSince.begin(), m_heldSince.end(), [](uint64_t held) { return held != 0; });
		for (int lfo = 0; lfo < 2; ++lfo)
			retriggerLfo(lfo, note, firstNote);

		const double from = glideFrom(); // before the notes it takes over fade out
		// Also in polyphonic mode, so that a key held when monophonic mode comes on is known as held (#1180).
		m_heldSince[note] = m_notes + 1;
		if (m_values[Monophonic] >= 0.5)
		{
			Voice* playing = monophonicVoice();
			// Legato: a note played while another is held only changes the pitch; the envelopes run on. Other notes,
			// held from before monophonic mode or still releasing, fade out as without legato.
			if (playing != nullptr && m_values[Legato] >= 0.5 && playing->held && !slices)
			{
				for (Voice& voice : m_voices)
					if (voice.active && &voice != playing)
						fadeOut(voice);
				playing->note = note;
				playing->channel = channel;
				playing->started = ++m_notes;
				glide(*playing, from);
				m_lastNote = note;
				playing->filter = filterFor(*playing, 0.0);
				return;
			}
			// Every voice fades out, also those of notes from before monophonic mode or still releasing.
			for (Voice& voice : m_voices)
				if (voice.active)
					fadeOut(voice);
		}
		start(channel, note, velocity, from);
	}

	void Sampler::noteOff(uint8_t channel, uint8_t note) noexcept
	{
		if (note >= m_heldSince.size())
			return;
		const bool monophonic = m_values[Monophonic] >= 0.5;
		// Also in polyphonic mode, so a key released then doesn't play again once monophonic mode is back.
		m_heldSince[note] = 0;
		// Voices of notes played before monophonic mode came on end like polyphonic ones.
		const Voice* const playing = monophonic ? monophonicVoice() : nullptr;
		for (Voice& voice : m_voices)
		{
			if (!voice.active || !voice.held || voice.note != note || voice.channel != channel)
				continue;
			if (&voice != playing)
			{
				release(voice);
				continue;
			}
			// A note it took over that is still held plays again.
			size_t latest = 0;
			for (size_t key = 1; key < m_heldSince.size(); ++key)
				if (m_heldSince[key] > m_heldSince[latest])
					latest = key;
			const auto back = static_cast<uint8_t>(latest);
			// A key held from before monophonic mode whose voice still sounds goes on sounding on its own.
			const auto sounding = [back](const Voice& other)
			{ return other.active && other.held && other.note == back && other.stage != Stage::Release; };
			if (m_heldSince[latest] == 0 || std::any_of(m_voices.begin(), m_voices.end(), sounding))
			{
				release(voice);
				continue;
			}
			// Back to a held key is legato, so it glides also with Fingered.
			const double from = voice.key;
			if (m_values[Legato] >= 0.5 && !voice.slice)
			{
				voice.note = back;
				glide(voice, from);
				m_lastNote = back;
				voice.filter = filterFor(voice, 0.0);
				continue;
			}
			const auto velocity = static_cast<uint16_t>(std::lround(voice.amplitude * 65535.0));
			fadeOut(voice);
			start(channel, back, velocity, from);
		}
	}

	dsp::Biquad Sampler::filterFor(const Voice& voice, double cutoffModulation) const noexcept
	{
		const double keys = voice.key - std::round(m_values[RootKey]);
		const double cutoff = std::clamp(
			m_values[Cutoff] * std::pow(2.0, (keys * m_values[KeyFollow] / 1200.0) + (cutoffModulation / 12.0)), 20.0,
			0.49 * m_sampleRate);
		// 0 % resonance is a Butterworth response, 100 % a Q of about 23.
		const double q = 0.7071 * std::pow(2.0, m_values[Resonance] / 20.0);
		const auto type = static_cast<int>(std::round(m_values[FilterType]));
		if (type == 1)
			return dsp::Biquad::highPass(m_sampleRate, cutoff, q);
		if (type == 2)
			return dsp::Biquad::bandPass(m_sampleRate, cutoff, q);
		return dsp::Biquad::lowPass(m_sampleRate, cutoff, q);
	}

	double Sampler::increment(const Voice& voice, const Sample& sample, double modulation) const noexcept
	{
		const bool keyed = !voice.slice && m_values[FixedPitch] < 0.5;
		const double semitones = (keyed ? voice.key - std::round(m_values[RootKey]) : 0.0) +
			(12.0 * std::round(m_values[Octave])) + std::round(m_values[Coarse]) + (m_values[Fine] / 100.0) +
			(m_bend * std::round(m_values[PitchBendRange])) + modulation;
		return std::pow(2.0, semitones / 12.0) * sample.sampleRate / m_sampleRate;
	}

	// The loop the voice plays, if any, in its positions: whether it alternates or wraps right now.
	Sampler::LoopRange Sampler::loopOf(const Voice& voice, double frames) const noexcept
	{
		LoopRange range;
		range.start = std::clamp(m_values[LoopStart] * frames, voice.from, voice.to);
		range.end = std::clamp(m_values[LoopEnd] * frames, voice.from, voice.to);
		const auto loop = static_cast<Loop>(std::lround(m_values[LoopMode]));
		if (voice.slice || m_values[OneShot] >= 0.5 || loop == Loop::None || range.end - range.start < 1.0)
			return range;
		const bool held = voice.held && voice.stage != Stage::Release;
		range.alternate = loop == Loop::Alternate || (loop == Loop::AlternateUntilRelease && held);
		range.wraps = loop == Loop::Continuous || (loop == Loop::UntilRelease && held) ||
			(loop == Loop::Once && !voice.loopedOnce);
		return range;
	}

	// Moves the voice on by step frames; false once it has played its range.
	bool Sampler::advance(Voice& voice, double step, double frames) const noexcept
	{
		voice.position += voice.direction * step;
		const LoopRange loop = loopOf(voice, frames);
		const double length = loop.end - loop.start;
		if (loop.alternate)
		{
			// Wherever a step goes, also past both ends of a short loop at a high pitch: the loop unfolded is a
			// cycle twice its length, forwards and then backwards.
			if ((voice.direction > 0.0 && voice.position >= loop.end) ||
				(voice.direction < 0.0 && voice.position <= loop.start))
			{
				const double x = voice.position - loop.start;
				double cycle = std::fmod(voice.direction > 0.0 ? x : (2.0 * length) - x, 2.0 * length);
				if (cycle < 0.0)
					cycle += 2.0 * length;
				voice.direction = cycle < length ? 1.0 : -1.0;
				voice.position = loop.start + (cycle < length ? cycle : (2.0 * length) - cycle);
			}
			return true;
		}
		voice.direction = 1.0; // a released alternating loop plays on to the end
		if (loop.wraps && voice.position >= loop.end)
		{
			voice.position = loop.start + std::fmod(voice.position - loop.start, length);
			voice.loopedOnce = true;
		}
		return voice.position < voice.to;
	}

	Sampler::EnvMode Sampler::envelopeMode(int envelope) const noexcept
	{
		uint32_t id = AmpEnvMode;
		if (envelope == PitchEnvelope)
			id = PitchEnvMode;
		else if (envelope == FilterEnvelope)
			id = FilterEnvMode;
		return static_cast<EnvMode>(std::clamp(static_cast<int>(std::lround(m_values[id])), 0, 3));
	}

	// How much the key's velocity scales an envelope's level (p. 724): 0 % none, 100 % the key's velocity.
	double Sampler::velocityScale(int envelope, const Voice& voice) const noexcept
	{
		uint32_t id = AmpEnvVelocity;
		if (envelope == PitchEnvelope)
			id = PitchEnvVelocity;
		else if (envelope == FilterEnvelope)
			id = FilterEnvVelocity;
		const double velocity = std::clamp(m_values[id] / 100.0, 0.0, 1.0);
		return (1.0 - velocity) + (velocity * voice.amplitude);
	}

	// Advances one voice's run through one of its envelopes by a frame and returns its level (pp. 724-725). Sustain
	// holds at the sustain node while the key is held and continues after it when released; Loop repeats from the
	// sustain node to the last one while held; One shot plays to the last node whatever the key does; Shaper repeats
	// the whole envelope, and the pitch and filter envelopes keep doing so after the key goes up while the amp
	// envelope stops playing at once (p. 724). A key released before the sustain node continues with the stages
	// after it, from the level it has then.
	double Sampler::envelope(
		Voice& voice, int envelope, const EnvelopeShape::Node* nodes, size_t count, int sustainNode) noexcept
	{
		EnvRun& run = voice.env[envelope];
		if (run.done)
			return run.level;
		const size_t last = count - 1;
		const EnvMode mode = envelopeMode(envelope);
		const bool amp = envelope == AmpEnvelope;
		const size_t sustain = std::min(static_cast<size_t>(sustainNode), last);
		run.time += 1.0 / m_sampleRate;
		// A frame's time can land a rounding off a node's time, so nodes count as reached within this much.
		const auto reached = [](double time, double nodeTime) { return time + 1e-9 >= nodeTime; };
		if (mode == EnvMode::Shaper && amp && run.released)
		{
			// Shaper: the amp envelope stops playing at once when the note is released (p. 724).
			run.level = 0.0;
			run.done = true;
			return run.level;
		}
		if (run.released && !run.jumped && mode != EnvMode::OneShot && mode != EnvMode::Shaper && run.node < sustain)
		{
			// Released before the sustain node: the envelope continues with the stages after it, from the level it
			// has now (p. 724).
			run.node = static_cast<uint16_t>(sustain);
			run.time = nodes[sustain].time;
			run.fromLevel = run.level;
			run.jumped = true;
		}
		if (mode == EnvMode::Shaper)
		{
			// Shaper loops the whole envelope, and the pitch and filter envelopes keep looping after the release.
			const double length = nodes[last].time;
			if (length > 0.0 && reached(run.time, length))
			{
				run.time -= length;
				run.node = 0;
			}
		}
		else if (!run.released)
		{
			if (mode == EnvMode::Sustain && reached(run.time, nodes[sustain].time))
			{
				run.time = nodes[sustain].time;
				run.node = static_cast<uint16_t>(sustain);
				run.level = nodes[sustain].level;
				return run.level;
			}
			if (mode == EnvMode::Loop && reached(run.time, nodes[last].time) && nodes[last].time > nodes[sustain].time)
			{
				run.time = nodes[sustain].time;
				run.node = static_cast<uint16_t>(sustain);
			}
		}
		while (run.node < last && reached(run.time, nodes[run.node + 1].time))
		{
			++run.node;
			run.jumped = false;
		}
		if (run.node >= last)
		{
			run.level = nodes[last].level;
			if (run.released || mode == EnvMode::OneShot)
				run.done = true;
		}
		else
		{
			const double from = nodes[run.node].time;
			const double span = nodes[run.node + 1].time - from;
			const double share = span > 0.0 ? std::clamp((run.time - from) / span, 0.0, 1.0) : 1.0;
			const double fromLevel = run.jumped ? run.fromLevel : nodes[run.node].level;
			run.level = fromLevel + ((nodes[run.node + 1].level - fromLevel) * share);
		}
		return run.level;
	}

	// The LFO's frequency in Hz (p. 729): the frequency parameter with Sync off, else the note value at the tempo.
	double Sampler::lfoFrequency(int lfo, double bpm) const noexcept
	{
		if (m_values[lfoParameter(lfo, LfoSync)] >= 0.5)
		{
			const auto note = static_cast<size_t>(
				std::clamp(static_cast<int>(std::lround(m_values[lfoParameter(lfo, LfoNote)])), 0, 15));
			const double quarters = dsp::Delay::noteValues()[note].quarters;
			return quarters > 0.0 ? bpm / (quarters * 60.0) : 0.0;
		}
		return std::max(m_values[lfoParameter(lfo, LfoFrequency)], 0.0);
	}

	// A note retriggers an LFO (p. 729): with Each note on every note-on, with First note when no other key is held.
	// The start phase is the phase parameter, or a random one with RND.
	void Sampler::retriggerLfo(int lfo, uint8_t note, bool firstNote) noexcept
	{
		const auto retrigger = static_cast<int>(std::lround(m_values[lfoParameter(lfo, LfoRetrigger)]));
		if (retrigger == 0 || (retrigger == 1 && !firstNote))
			return;
		if (m_values[lfoParameter(lfo, LfoRandomPhase)] >= 0.5)
			m_lfo[lfo].phase = hash01((m_notes * 128ULL) + note);
		else
			m_lfo[lfo].phase = std::clamp(m_values[lfoParameter(lfo, LfoPhase)], 0.0, 1.0);
	}

	// One LFO's output at a phase (p. 729): the waveform, with the shape parameter bending it, scaled by the
	// modulation wheel's share.
	double Sampler::lfoWave(int lfo, double phase) const noexcept
	{
		const auto waveform =
			static_cast<int>(std::clamp(static_cast<int>(std::lround(m_values[lfoParameter(lfo, LfoWaveform)])), 0, 7));
		const double shape = std::clamp(m_values[lfoParameter(lfo, LfoShape)], 0.0, 1.0);
		const double p = phase - std::floor(phase);
		double value = 0.0;
		switch (waveform)
		{
		case 1: // Triangle, the shape flattens it towards a trapezoid
		{
			const double triangle = p < 0.5 ? (4.0 * p) - 1.0 : 3.0 - (4.0 * p);
			value = std::clamp(triangle / std::max(1.0 - (0.8 * shape), 0.2), -1.0, 1.0);
			break;
		}
		case 2: // Saw, the shape goes ramp down, triangle, ramp up
		{
			const double down = (2.0 * p) - 1.0;
			const double up = 1.0 - (2.0 * p);
			const double triangle = p < 0.5 ? (4.0 * p) - 1.0 : 3.0 - (4.0 * p);
			value = shape < 0.5 ? (down * (1.0 - (2.0 * shape))) + (triangle * (2.0 * shape))
								: (triangle * (2.0 - (2.0 * shape))) + (up * ((2.0 * shape) - 1.0));
			break;
		}
		case 3: // Pulse, the shape is the high state's share
		{
			const double duty = 0.05 + (0.9 * shape);
			value = p < duty ? 1.0 : -1.0;
			break;
		}
		case 4: // Ramp, the shape adds silence before the ramp up
		{
			const double silence = 1.0 - shape;
			value = p < silence ? 0.0 : -1.0 + (2.0 * (p - silence) / std::max(shape, 1e-6));
			break;
		}
		case 5: // Log, the shape bends the ramp's curvature from negative to positive
		{
			const double t = (2.0 * p) - 1.0;
			const double k = std::pow(2.0, (0.5 - shape) * 4.0);
			value = std::copysign(std::pow(std::abs(t), k), t);
			break;
		}
		case 6:
		case 7: // S&H, stepped random values, the shape ramps between the steps; S&H 2's alternate high and low
		{
			const double x = p * 8.0;
			const auto segment = static_cast<uint64_t>(x);
			const double frac = x - static_cast<double>(segment);
			const uint64_t salt = waveform == 7 ? 0x9E37ULL : 0ULL;
			const double a = hash01((segment * 2) + lfo + salt);
			const double b = hash01(((segment + 1) * 2) + lfo + salt);
			double low = (a * 2.0) - 1.0;
			double high = (b * 2.0) - 1.0;
			if (waveform == 7)
			{
				low = (segment % 2 == 0 ? 1.0 : -1.0) * (0.5 + (0.5 * a));
				high = ((segment + 1) % 2 == 0 ? 1.0 : -1.0) * (0.5 + (0.5 * b));
			}
			value =
				frac < (1.0 - shape) ? low : low + ((high - low) * ((frac - (1.0 - shape)) / std::max(shape, 1e-6)));
			break;
		}
		default: // Sine, the shape adds harmonics
		{
			const double sine = std::sin(2.0 * g_pi * p);
			value = ((1.0 - shape) * sine) + (shape * std::tanh(3.0 * sine));
			break;
		}
		}
		const double wheel = std::clamp(m_values[lfoParameter(lfo, LfoModWheel)] / 100.0, 0.0, 1.0);
		return value * (1.0 - (wheel * (1.0 - m_wheel)));
	}

	void Sampler::render(
		const graph::ProcessContext& context, uint32_t begin, uint32_t end, const Sample& sample) noexcept
	{
		for (int c = 0; c < context.channels; ++c)
			std::memset(context.audio[c] + begin, 0, (end - begin) * sizeof(float));
		if (context.channels == 0 || m_trim.frames == 0)
			return;
		const Modulations& modulations = *m_current;
		// The amp envelope's nodes of this block: its attack, sustain and release nodes from the Attack, Decay,
		// Sustain and Release parameters, then its own nodes from the channel's values (p. 726).
		const EnvelopeShape& ampShape = modulations.envelopes[AmpEnvelope];
		const size_t ampCount = std::max(ampShape.nodes.size(), size_t{4});
		const double attack = m_values[Attack] / 1000.0;
		const double decay = m_values[Decay] / 1000.0;
		const double release = m_values[Release] / 1000.0;
		m_ampNodes[0] = {0.0, 0.0};
		m_ampNodes[1] = {attack, 1.0};
		m_ampNodes[2] = {attack + decay, std::clamp(m_values[Sustain] / 100.0, 0.0, 1.0)};
		m_ampNodes[3] = {attack + decay + release, 0.0};
		for (size_t node = 4; node < ampCount; ++node)
		{
			m_ampNodes[node] = ampShape.nodes[node];
			m_ampNodes[node].time = std::max(m_ampNodes[node].time, m_ampNodes[node - 1].time);
		}
		const int ampSustain = std::clamp(ampShape.sustain, 0, static_cast<int>(ampCount) - 1);
		const EnvelopeShape& pitchShape = modulations.envelopes[PitchEnvelope];
		const EnvelopeShape& filterShape = modulations.envelopes[FilterEnvelope];
		const int64_t frames = m_trim.frames;
		const int64_t trimFrom = m_trim.from;
		const bool reverse = m_values[Reverse] >= 0.5;
		const bool stereo = !sample.right.empty();
		// The sample's frame index (from its end when reversed) of channel, silence outside it; the sample is the part
		// of the file that Trim Sample leaves.
		const auto at = [&](const std::vector<float>& data, int64_t index) -> double
		{
			if (index < 0 || index >= frames)
				return 0.0;
			return data[static_cast<size_t>(trimFrom + (reverse ? frames - 1 - index : index))];
		};
		// The quality (p. 718): Standard reads between frames with Catmull-Rom, High, Best and Extreme with a windowed
		// sinc of 8, 16 and 32 frames, Vintage holds 12-bit frames of a lower rate. Quality and Turntable are only
		// available while Warp is off (p. 718): a warped sample is transposed with Standard.
		const bool warped = m_values[Warp] >= 0.5;
		const int quality = warped ? 0 : std::clamp(static_cast<int>(std::lround(m_values[Quality])), 0, 4);
		const int half = quality >= 1 && quality <= 3 ? 2 << quality : 0;
		const double speed =
			warped ? 1.0 : g_turntableSpeeds[static_cast<size_t>(std::clamp(std::lround(m_values[Turntable]), 0L, 2L))];
		const double hold = std::max(sample.sampleRate * speed / g_vintageRate, 1.0); // the sample's frames per frame
		const auto read = [&](const std::vector<float>& data, double position, double cutoff)
		{
			const double whole = std::floor(position);
			const auto i = static_cast<int64_t>(whole);
			const double t = position - whole;
			if (quality == 4)
			{
				const auto held = static_cast<int64_t>(std::floor(std::floor(position / hold) * hold));
				return std::round(at(data, held) * 2048.0) / 2048.0;
			}
			if (half == 0)
				return hermite(at(data, i - 1), at(data, i), at(data, i + 1), at(data, i + 2), t);
			if (t == 0.0 && cutoff >= 1.0)
				return at(data, i);
			return sinc([&](int64_t index) { return at(data, index); }, i, t, half, cutoff);
		};
		const auto length = static_cast<double>(frames);
		// The fades and the loop's crossfade (p. 717), in frames.
		const double fadeIn = std::max(m_values[FadeIn], 0.0) * length;
		const double fadeOut = std::max(m_values[FadeOut], 0.0) * length;
		const double crossfade = std::max(m_values[LoopCrossfade], 0.0) * length;
		// The slices' fades (p. 720), in the sample's frames, which slices play at its own pitch.
		const double sliceFadeIn = milliseconds(m_values[SliceFadeIn], sample.sampleRate);
		const double sliceFadeOut = milliseconds(m_values[SliceFadeOut], sample.sampleRate);
		const double gain = dsp::dbToGain(m_values[Volume] + m_values[Gain]);
		const double pan = std::clamp(m_values[Pan], -1.0, 1.0);
		const bool filter = m_values[FilterOn] >= 0.5;
		const double drive = filter && m_values[Drive] > 0.0 ? dsp::dbToGain(m_values[Drive]) : 0.0; // p. 722
		// The two LFOs are calculated once per frame and feed all voices (p. 728): what they add to the pitch and
		// cutoff in semitones, to the volume in dB and to the pan, from the destination parameters (pp. 721-722).
		const double bpm = context.transport.tempo > 0.0 ? context.transport.tempo : 120.0;
		const auto lfoSource = [this](uint32_t parameter)
		{
			const double value = m_values[parameter];
			return value < 0.5 ? -1 : static_cast<int>(std::lround(value)) - 1;
		};
		const int pitchLfo = lfoSource(PitchLfo);
		const int filterLfo = lfoSource(FilterLfo);
		const int volumeLfo = lfoSource(VolumeLfo);
		const int panLfo = lfoSource(PanLfo);
		for (uint32_t i = begin; i < end; ++i)
		{
			double wave[2] = {0.0, 0.0};
			for (int lfo = 0; lfo < 2; ++lfo)
			{
				m_lfo[lfo].phase += lfoFrequency(lfo, bpm) / m_sampleRate;
				m_lfo[lfo].phase -= std::floor(m_lfo[lfo].phase);
				wave[lfo] = lfoWave(lfo, m_lfo[lfo].phase);
			}
			std::array<float, 4>& mod = m_frameMod[i];
			mod[0] = pitchLfo >= 0 ? static_cast<float>(wave[pitchLfo] * m_values[PitchLfoDepth]) : 0.0f;
			mod[1] = filterLfo >= 0 ? static_cast<float>(wave[filterLfo] * m_values[FilterLfoDepth]) : 0.0f;
			mod[2] = volumeLfo >= 0 ? static_cast<float>(wave[volumeLfo] * m_values[VolumeLfoDepth]) : 0.0f;
			mod[3] = panLfo >= 0 ? static_cast<float>(wave[panLfo] * m_values[PanLfoDepth]) : 0.0f;
		}
		float* left = context.audio[0];
		float* right = context.channels > 1 ? context.audio[1] : nullptr;
		for (Voice& voice : m_voices)
		{
			if (!voice.active)
				continue;
			// The pitch and filter envelopes (pp. 722-725) and the LFOs (pp. 721-722, 728) move the pitch and
			// cutoff, but their increment() and filterFor() are a pow and a biquad design per voice, so with no
			// modulation they run once per block, as before, and while one is active only every few frames,
			// counted per voice so that any block size updates on the same frames. The key still moves per
			// frame while it glides.
			const bool pitchLive = m_values[PitchEnvAmount] != 0.0 || (pitchLfo >= 0 && m_values[PitchLfoDepth] != 0.0);
			const bool filterLive =
				m_values[FilterEnvAmount] != 0.0 || (filterLfo >= 0 && m_values[FilterLfoDepth] != 0.0);
			if (!pitchLive)
				voice.step = increment(voice, sample, 0.0);
			if (filter && !filterLive)
				voice.filter = filterFor(voice, 0.0);
			for (uint32_t i = begin; i < end && voice.active; ++i)
			{
				const std::array<float, 4>& mod = m_frameMod[i];
				if (voice.glide > 0.0)
				{
					const double distance = static_cast<double>(voice.note) - voice.key;
					const bool there = std::abs(distance) <= voice.glide;
					voice.key = there ? voice.note : voice.key + std::copysign(voice.glide, distance);
					voice.glide = there ? 0.0 : voice.glide;
				}
				// The pitch and filter envelopes (pp. 722-725) and the LFOs (pp. 721-722, 728) move the pitch and
				// cutoff.
				const double pitchEnvelope = envelope(voice, PitchEnvelope, pitchShape.nodes.data(),
												 pitchShape.nodes.size(), pitchShape.sustain) *
					m_values[PitchEnvAmount] * velocityScale(PitchEnvelope, voice);
				const double filterEnvelope = envelope(voice, FilterEnvelope, filterShape.nodes.data(),
												  filterShape.nodes.size(), filterShape.sustain) *
					m_values[FilterEnvAmount] * velocityScale(FilterEnvelope, voice);
				++voice.modTick;
				const bool modDue = voice.modTick >= g_samplerModFrames;
				if (modDue)
					voice.modTick = 0;
				if (voice.glide > 0.0 || (pitchLive && modDue))
					voice.step = increment(voice, sample, pitchEnvelope + mod[0]);
				if (filter && filterLive && modDue)
					voice.filter = filterFor(voice, filterEnvelope + mod[1]);
				// A loop that wraps blends its last frames into those between Start and its start, which it goes on
				// with.
				const LoopRange loop = loopOf(voice, length);
				const double fading =
					loop.wraps ? std::min({crossfade, loop.end - loop.start, loop.start - voice.from}) : 0.0;
				const double blend =
					fading > 0.0 ? std::clamp((voice.position - (loop.end - fading)) / fading, 0.0, 1.0) : 0.0;
				// Played faster than the sample's rate, the sinc filters what would alias.
				const double cutoff = voice.step > 1.0 ? 1.0 / voice.step : 1.0;
				const auto play = [&](const std::vector<float>& data)
				{
					const double value = read(data, voice.position, cutoff);
					return blend > 0.0
						? value + (blend * (read(data, voice.position - (loop.end - loop.start), cutoff) - value))
						: value;
				};
				double l = play(sample.left);
				double r = stereo ? play(sample.right) : l;
				// The fades belong to the sample's range, slices have their own (p. 720).
				double fade = 1.0;
				const double in = voice.slice ? sliceFadeIn : fadeIn;
				const double out = voice.slice ? sliceFadeOut : fadeOut;
				if (in > 0.0)
					fade = std::min(fade, (voice.position - voice.from) / in);
				if (out > 0.0)
					fade = std::min(fade, (voice.to - voice.position) / out);
				// The amp envelope (pp. 722-725), or the few ms a note it takes over fades out.
				EnvRun& ampRun = voice.env[AmpEnvelope];
				double amp;
				if (voice.fading)
				{
					ampRun.level -= voice.releaseStep;
					if (ampRun.level <= 0.0)
					{
						ampRun.level = 0.0;
						voice.active = false;
					}
					amp = ampRun.level;
				}
				else
				{
					amp = envelope(voice, AmpEnvelope, m_ampNodes.data(), ampCount, ampSustain) *
						velocityScale(AmpEnvelope, voice);
					if (ampRun.done && ampRun.level <= 0.0)
						voice.active = false;
				}
				const double volumeLfoGain = std::pow(10.0, mod[2] / 20.0);
				const double panned = std::clamp(pan + mod[3], -1.0, 1.0);
				const double leftPan = std::min(1.0, 1.0 - panned);
				const double rightPan = std::min(1.0, 1.0 + panned);
				const double scale = voice.amplitude * gain * volumeLfoGain * amp * std::max(fade, 0.0);
				l *= scale;
				r *= scale;
				if (drive > 0.0)
				{
					l = std::tanh(l * drive);
					r = std::tanh(r * drive);
				}
				if (filter)
				{
					l = voice.state[0].process(voice.filter, l);
					r = voice.state[1].process(voice.filter, r);
				}
				if (right != nullptr)
				{
					left[i] += static_cast<float>(l * leftPan);
					right[i] += static_cast<float>(r * rightPan);
				}
				else
				{
					left[i] += static_cast<float>(0.5 * (l + r));
				}
				if (!advance(voice, voice.step, static_cast<double>(frames)))
					voice.active = false;
			}
			for (dsp::BiquadState& state : voice.state)
				state.flush();
		}
	}

	void Sampler::process(const graph::ProcessContext& context) noexcept
	{
		const PlayedSample& played = m_sample.acquire();
		const Sample& sample = *played.sample;
		if (played.generation != m_playingGeneration)
		{
			// A new stretch of the same source replaces the one the voices play: their place in the source stays, so
			// they continue there at the new length rather than jumping (#1122). A new source starts afresh.
			if (m_playingGeneration != 0 && played.sourceSerial == m_playingSourceSerial && m_playingFrames > 0 &&
				sample.frames() > 0)
			{
				const double scale = static_cast<double>(sample.frames()) / static_cast<double>(m_playingFrames);
				if (std::abs(scale - 1.0) > 1e-12)
					for (Voice& voice : m_voices)
					{
						if (!voice.active)
							continue;
						voice.position *= scale;
						voice.from *= scale;
						voice.to *= scale;
					}
			}
			m_playingGeneration = played.generation;
			m_playingSourceSerial = played.sourceSerial;
			m_playingFrames = sample.frames();
		}
		m_playing = &sample;
		// Only here: acquiring again would let the command thread free the one the block still uses (#3290).
		const Modulations& modulations = *m_modulations.acquire();
		m_current = &modulations;
		m_trim = trimmedFrames(modulations.trimStart, modulations.trimEnd, sample.frames());
		splitAtEvents(
			context,
			[this](const graph::ProcessEvent& event)
			{
				switch (event.type)
				{
				case graph::ProcessEvent::Type::NoteOn:
					noteOn(event.channel, event.key, event.velocity);
					break;
				case graph::ProcessEvent::Type::NoteOff:
					noteOff(event.channel, event.key);
					break;
				case graph::ProcessEvent::Type::Parameter:
					setParameter(event.parameter, event.parameterValue);
					break;
				case graph::ProcessEvent::Type::PitchBend:
					m_bend = (static_cast<double>(event.value) - 2147483648.0) / 2147483648.0;
					break;
				case graph::ProcessEvent::Type::Controller:
					// All Sound Off silences the channel's voices at once, Reset All Controllers resets the bend:
					// MIDI Reset sends both (reference manual p. 716). All Sound Off also forgets the held keys, so
					// monophonic mode doesn't bring a stuck key back when another key is released. The modulation
					// wheel scales the LFOs' output (p. 729).
					if (event.key == 120)
					{
						for (Voice& voice : m_voices)
							voice.active = voice.active && voice.channel != event.channel;
						m_heldSince.fill(0);
					}
					else if (event.key == 121)
					{
						m_bend = 0.0;
					}
					else if (event.key == 1)
					{
						m_wheel = event.value / 4294967295.0;
					}
					break;
				case graph::ProcessEvent::Type::ChannelPressure:
				case graph::ProcessEvent::Type::PolyPressure:
				case graph::ProcessEvent::Type::Program:
				case graph::ProcessEvent::Type::SysEx:
				case graph::ProcessEvent::Type::NoteExpression:
					break;
				}
			},
			[this, &context, &sample](uint32_t begin, uint32_t end) { render(context, begin, end, sample); });
	}
}
