// SPDX-License-Identifier: GPL-3.0-or-later
#include "engine/audio/hrtfsource.h"

#include "engine/audiofile/resampler.h"
#include "engine/document/surroundpan.h"
#include "engine/engine.h"
#include "engine/settings/usersettings.h"
#include "platform/log.h"

#include <mysofa.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <fstream>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

namespace gnubase::engine
{
	namespace
	{
		// A file from outside is untrusted (#190): a measured set of a few thousand directions with 256 taps is a few
		// megabytes, and the decoder has no use for more than these.
		constexpr std::uintmax_t g_maxFileBytes = 64u * 1024u * 1024u;
		constexpr size_t g_maxMeasurements = 8192;
		constexpr size_t g_maxTaps = 4096;
		constexpr double g_minSampleRate = 8000.0;
		constexpr double g_maxSampleRate = 384000.0;
		constexpr size_t g_ears = 2;
		constexpr size_t g_orders = 4;
		constexpr double g_pi = 3.14159265358979323846;
		constexpr size_t g_gridPoints = 26;
		// The farthest a measurement may lie from a direction of the decoder's grid: a set that measures the sphere
		// more coarsely would give the decoder filters of the wrong directions.
		constexpr double g_maxGridAngle = 30.0;

		// The 26 directions of the decoder's grid, the 6 axes, the 12 edge midpoints and the 8 cube corners (front,
		// left and up), with the Lebedev quadrature weights that integrate a function's average over the sphere.
		struct GridPoint
		{
			double x = 0.0;
			double y = 0.0;
			double z = 0.0;
			double weight = 0.0;
		};

		std::array<GridPoint, g_gridPoints> makeGrid()
		{
			std::array<GridPoint, g_gridPoints> points{};
			size_t count = 0;
			for (size_t axis = 0; axis < 3; ++axis)
				for (const double sign : {-1.0, 1.0})
				{
					std::array<double, 3> direction{};
					direction[axis] = sign;
					points[count++] = {direction[0], direction[1], direction[2], 1.0 / 21.0};
				}
			const double edge = 1.0 / std::sqrt(2.0);
			for (size_t first = 0; first < 3; ++first)
				for (size_t second = first + 1; second < 3; ++second)
					for (const double firstSign : {-1.0, 1.0})
						for (const double secondSign : {-1.0, 1.0})
						{
							std::array<double, 3> direction{};
							direction[first] = firstSign * edge;
							direction[second] = secondSign * edge;
							points[count++] = {direction[0], direction[1], direction[2], 4.0 / 105.0};
						}
			const double corner = 1.0 / std::sqrt(3.0);
			for (const double x : {-corner, corner})
				for (const double y : {-corner, corner})
					for (const double z : {-corner, corner})
						points[count++] = {x, y, z, 9.0 / 280.0};
			return points;
		}

		const std::array<GridPoint, g_gridPoints>& grid()
		{
			static const std::array<GridPoint, g_gridPoints> points = makeGrid();
			return points;
		}

		// The max-rE weights of the orders 0 to 4 for a sound field of the given order, as tools/hrtf makes them.
		std::array<double, 5> maxReWeights(size_t order)
		{
			const double e = std::cos(g_pi / 180.0 * 137.9 / (static_cast<double>(order) + 1.51));
			const double e2 = e * e;
			return {1.0, e, ((3.0 * e2) - 1.0) / 2.0, e * ((5.0 * e2) - 3.0) / 2.0,
				((35.0 * e2 * e2) - (30.0 * e2) + 3.0) / 8.0};
		}

		// The order of an Ambisonics component.
		size_t degreeOf(size_t component) noexcept
		{
			size_t order = 0;
			while ((order + 1) * (order + 1) <= component)
				++order;
			return order;
		}

		// Why the reader refused a file, for the user.
		std::string refusal(int code)
		{
			switch (code)
			{
			case MYSOFA_NO_MEMORY:
				return "there is not enough memory for it";
			case MYSOFA_READ_ERROR:
				return "it is truncated";
			case MYSOFA_INTERNAL_ERROR:
				return "the reader failed";
			case MYSOFA_OK:
				return {};
			default:
				return "it is not a SOFA file of measured head-related impulse responses";
			}
		}

		// A file's measurements as the decoder's grid needs them: the impulse response of each of its directions, one
		// left and one right ear, at the file's sample rate.
		struct Measurements
		{
			std::vector<float> ir; // [point][ear][tap]
			size_t taps = 0;
			double sampleRate = 0.0;
		};

		std::optional<std::vector<char>> readFile(const std::filesystem::path& file, std::string& error)
		{
			std::error_code code;
			const std::uintmax_t bytes = std::filesystem::file_size(file, code);
			if (code || bytes == 0)
			{
				error = "the file cannot be read";
				return std::nullopt;
			}
			if (bytes > g_maxFileBytes)
			{
				error = "the file is larger than 64 MB";
				return std::nullopt;
			}
			std::ifstream stream(file, std::ios::binary);
			if (!stream)
			{
				error = "the file cannot be read";
				return std::nullopt;
			}
			std::vector<char> data(static_cast<size_t>(bytes));
			if (!stream.read(data.data(), static_cast<std::streamsize>(data.size())))
			{
				error = "the file cannot be read";
				return std::nullopt;
			}
			return data;
		}

		// The file's measurements of the decoder's grid, or why it cannot give them.
		std::optional<Measurements> readMeasurements(const std::filesystem::path& file, std::string& error)
		{
			std::optional<std::vector<char>> data = readFile(file, error);
			if (!data.has_value())
				return std::nullopt;
			int status = MYSOFA_OK;
			MYSOFA_HRTF* const hrtf = mysofa_load_data(data->data(), data->size(), &status);
			data.reset();
			if (hrtf == nullptr)
			{
				error = refusal(status);
				return std::nullopt;
			}
			const std::unique_ptr<MYSOFA_HRTF, void (*)(MYSOFA_HRTF*)> loaded(hrtf, &mysofa_free);
			status = mysofa_check(hrtf);
			if (status != MYSOFA_OK)
			{
				error = refusal(status);
				return std::nullopt;
			}
			if (hrtf->C != 3)
			{
				error = "its directions are not of three coordinates";
				return std::nullopt;
			}
			if (hrtf->R != g_ears)
			{
				error = "it does not hold the two ears of a pair";
				return std::nullopt;
			}
			if (hrtf->M == 0 || hrtf->M > g_maxMeasurements)
			{
				error = "it holds more measurements than the 8192 the decoder reads";
				return std::nullopt;
			}
			if (hrtf->N == 0 || hrtf->N > g_maxTaps)
			{
				error = "its impulse responses are longer than the 4096 taps the decoder reads";
				return std::nullopt;
			}
			if (hrtf->DataIR.elements < hrtf->M * hrtf->R * hrtf->N ||
				hrtf->SourcePosition.elements < hrtf->M * hrtf->C)
			{
				error = "it is truncated";
				return std::nullopt;
			}
			const double rate = hrtf->DataSamplingRate.elements > 0 ? hrtf->DataSamplingRate.values[0] : 0.0;
			if (!(rate >= g_minSampleRate && rate <= g_maxSampleRate))
			{
				error = "its sample rate is not one between 8 and 384 kHz";
				return std::nullopt;
			}
			// The ears are where the file says they are: the left one has the larger y in the reader's cartesian
			// axes, which run to the front, to the left and up.
			if (hrtf->ReceiverPosition.elements != hrtf->R * hrtf->C)
			{
				error = "its receivers move between the measurements";
				return std::nullopt;
			}
			const size_t left = hrtf->ReceiverPosition.values[hrtf->C + 1] > hrtf->ReceiverPosition.values[1] ? 1 : 0;
			const std::array<size_t, g_ears> ears = {left, 1 - left};
			// The reader turns a file's angles into the directions they compare with the grid's.
			mysofa_tocartesian(hrtf);
			Measurements measurements;
			measurements.taps = hrtf->N;
			measurements.sampleRate = rate;
			measurements.ir.assign(g_gridPoints * g_ears * hrtf->N, 0.0f);
			for (size_t point = 0; point < g_gridPoints; ++point)
			{
				const GridPoint& target = grid()[point];
				size_t closest = hrtf->M;
				double closestDot = -2.0;
				for (size_t measurement = 0; measurement < hrtf->M; ++measurement)
				{
					const float* const position = hrtf->SourcePosition.values + (measurement * hrtf->C);
					const double length = std::sqrt(static_cast<double>(position[0]) * position[0] +
						static_cast<double>(position[1]) * position[1] + static_cast<double>(position[2]) * position[2]);
					if (!(length > 0.0))
						continue;
					const double dot = ((static_cast<double>(position[0]) * target.x) +
										   (static_cast<double>(position[1]) * target.y) +
										   (static_cast<double>(position[2]) * target.z)) /
						length;
					if (dot > closestDot)
					{
						closestDot = dot;
						closest = measurement;
					}
				}
				if (closest == hrtf->M)
				{
					error = "it holds no direction";
					return std::nullopt;
				}
				if (std::acos(std::clamp(closestDot, -1.0, 1.0)) * 180.0 / g_pi > g_maxGridAngle)
				{
					error = "its measurements are more than 30 degrees away from the directions the decoder needs";
					return std::nullopt;
				}
				const float* const responses = hrtf->DataIR.values + (closest * hrtf->R * hrtf->N);
				for (size_t ear = 0; ear < g_ears; ++ear)
					std::copy_n(responses + (ears[ear] * hrtf->N), measurements.taps,
						measurements.ir.begin() + static_cast<std::ptrdiff_t>(((point * g_ears) + ear) * measurements.taps));
			}
			return measurements;
		}

		// The filters of an order from the grid's measurements, resampled to the project's sample rate and normalized
		// to an average power of 1 over the sphere, as tools/hrtf makes the built-in set's.
		std::shared_ptr<const BinauralFilters> makeFilters(
			const Measurements& measurements, size_t order, double sampleRate)
		{
			const size_t width = order + 1;
			const size_t components = width * width;
			std::array<std::array<double, g_maxFormatSpeakers>, g_gridPoints> harmonics{};
			for (size_t point = 0; point < g_gridPoints; ++point)
				ambisonicsHarmonics(grid()[point].x, grid()[point].y, grid()[point].z, harmonics[point]);
			const std::array<double, 5> weights = maxReWeights(order);
			const size_t taps = static_cast<size_t>(
				std::max<int64_t>(1, std::llround(measurements.taps * sampleRate / measurements.sampleRate)));
			auto filters = std::make_shared<BinauralFilters>();
			filters->components = components;
			filters->taps = taps;
			filters->filters.assign(components * g_ears * taps, 0.0f);
			// Resampling keeps the responses' band at the project's rate; scaling by the rate ratio keeps their gain
			// the same as at the file's.
			const auto scale = static_cast<float>(measurements.sampleRate / sampleRate);
			Resampler resampler(measurements.sampleRate, sampleRate, 1, measurements.taps);
			std::vector<float> response(measurements.taps);
			std::vector<float> resampled;
			std::array<double, g_gridPoints> factor{};
			for (size_t ear = 0; ear < g_ears; ++ear)
				for (size_t component = 0; component < components; ++component)
				{
					const size_t degree = degreeOf(component);
					for (size_t point = 0; point < g_gridPoints; ++point)
						factor[point] = grid()[point].weight * harmonics[point][component] * weights[degree] *
							static_cast<double>((2 * degree) + 1);
					for (size_t tap = 0; tap < measurements.taps; ++tap)
					{
						double sum = 0.0;
						for (size_t point = 0; point < g_gridPoints; ++point)
							sum += factor[point] * measurements.ir[((point * g_ears) + ear) * measurements.taps + tap];
						response[tap] = static_cast<float>(sum);
					}
					float* const target = filters->filters.data() + (((ear * components) + component) * taps);
					if (measurements.sampleRate == sampleRate)
					{
						for (size_t tap = 0; tap < taps; ++tap)
							target[tap] = tap < response.size() ? response[tap] * scale : 0.0f;
					}
					else
					{
						resampler.reset();
						resampled.clear();
						resampler.process(response.data(), response.size(), resampled);
						resampler.finish(resampled);
						for (size_t tap = 0; tap < taps; ++tap)
							target[tap] = tap < resampled.size() ? resampled[tap] * scale : 0.0f;
					}
				}
			// The average power over the sphere, so that a sound field of any order plays at the same level.
			double power = 0.0;
			for (size_t component = 0; component < components; ++component)
			{
				const size_t degree = degreeOf(component);
				double energy = 0.0;
				for (size_t ear = 0; ear < g_ears; ++ear)
				{
					const float* const values = filters->filters.data() + (((ear * components) + component) * taps);
					for (size_t tap = 0; tap < taps; ++tap)
						energy += static_cast<double>(values[tap]) * values[tap];
				}
				power += energy / static_cast<double>((2 * degree) + 1);
			}
			const auto normalizer = static_cast<float>(power > 0.0 ? 1.0 / std::sqrt(power) : 1.0);
			for (float& value : filters->filters)
				value *= normalizer;
			return filters;
		}
	}

	struct HrtfSource::Impl
	{
		explicit Impl(const settings::Store& userSettings) : settings(userSettings) {}

		// What the file the settings name holds and the filters made from it, for a sample rate.
		struct Set
		{
			std::string file;
			std::filesystem::file_time_type written{};
			std::uintmax_t bytes = 0;
			Measurements measurements;
			double sampleRate = 0.0; // the rate the filters below are for
			std::array<std::shared_ptr<const BinauralFilters>, 5> orders;
		};

		Json status() const
		{
			return {{"mode", mode}, {"file", file}, {"available", set != nullptr}, {"error", error}};
		}

		// Reads the file the settings name, when it is not the one the last call read or it changed on disk, and
		// says why it cannot be used if it cannot.
		void load()
		{
			set.reset();
			error.clear();
			// The file is read whichever the mode plays: a panel offers File once there is one that can be played.
			if (file.empty())
			{
				if (mode == "file")
					error = "no SOFA file is loaded";
				return;
			}
			std::error_code code;
			const std::filesystem::file_time_type written = std::filesystem::last_write_time(file, code);
			const std::uintmax_t bytes = code ? 0 : std::filesystem::file_size(file, code);
			if (loaded && loaded->file == file && loaded->written == written && loaded->bytes == bytes)
			{
				set = std::move(loaded);
				return;
			}
			loaded.reset();
			auto next = std::make_unique<Set>();
			next->file = file;
			next->written = written;
			next->bytes = bytes;
			std::string why;
			std::optional<Measurements> measurements = readMeasurements(file, why);
			if (!measurements.has_value())
			{
				error = why;
				logging::warning("The SOFA file {} cannot be used, so the built-in head-related transfer functions "
								 "play instead: {}",
					file, why);
				return;
			}
			next->measurements = std::move(*measurements);
			set = std::move(next);
		}

		const settings::Store& settings;
		Engine* engine = nullptr;
		std::string mode = "standard";
		std::string file;
		std::string error;
		std::unique_ptr<Set> set;    // the file's measurements and filters, while the decoder can play them
		std::unique_ptr<Set> loaded; // the same after another file took its place, to be found again when it returns
		bool changed = false;
	};

	HrtfSource::HrtfSource(const settings::Store& settings) : m_impl(std::make_unique<Impl>(settings))
	{
	}

	HrtfSource::~HrtfSource() = default;

	void HrtfSource::apply(CommandContext* context)
	{
		const std::string mode = m_impl->settings.get(settings::g_hrtfMode);
		const std::string file = m_impl->settings.get(settings::g_hrtfFile);
		if (mode != m_impl->mode || file != m_impl->file)
		{
			m_impl->mode = mode;
			m_impl->file = file;
			m_impl->changed = true;
		}
		m_impl->load();
		if (context != nullptr && m_impl->changed)
			context->emit("hrtf.changed", m_impl->status());
	}

	std::shared_ptr<const BinauralFilters> HrtfSource::filters(int order, double sampleRate)
	{
		if (order < 1 || order > static_cast<int>(g_orders) || !(sampleRate > 0.0))
			return nullptr;
		Impl::Set* const set = m_impl->mode == "file" ? m_impl->set.get() : nullptr;
		if (set == nullptr)
			return binauralFilters(order, sampleRate);
		if (set->sampleRate != sampleRate)
		{
			set->sampleRate = sampleRate;
			set->orders = {};
		}
		std::shared_ptr<const BinauralFilters>& found = set->orders[static_cast<size_t>(order)];
		if (!found)
			found = makeFilters(set->measurements, static_cast<size_t>(order), sampleRate);
		return found ? found : binauralFilters(order, sampleRate);
	}

	Json HrtfSource::status() const
	{
		return m_impl->status();
	}

	bool HrtfSource::takeChanged() noexcept
	{
		return std::exchange(m_impl->changed, false);
	}

	void HrtfSource::registerCommands(Engine& engine)
	{
		m_impl->engine = &engine;
		const Json mode = {{"type", "string"}, {"enum", {"standard", "file"}}};
		const Json state = {{"type", "object"}, {"additionalProperties", false},
			{"properties",
				{{"mode", mode},
					{"file", {{"type", "string"}}},
					{"available", {{"type", "boolean"}}},
					{"error", {{"type", "string"}}}}},
			{"required", {"mode", "file", "available", "error"}}};
		engine.registerCommand(
			{"hrtf.get", 1,
				"The head-related transfer functions the Ambisonics decoder decodes with in its Headphones mode "
				"(reference manual pp. 860-861, docs/features/surround.md): the mode the user chose (standard for the "
				"built-in set, file for the measurements of the SOFA file hrtf.file names, which the user loads), the "
				"file, available (whether the decoder plays the file's measurements), and error (why it doesn't, when "
				"it can't: the file is missing, damaged or beyond the limits of what is read). Without a file the "
				"built-in set plays, whichever the mode says.",
				CommandInfo{}.parameters, state, true},
			[this](CommandContext&) { return status(); });
		engine.registerCommand(
			{"hrtf.set", 1,
				"Sets the head-related transfer functions the Ambisonics decoder decodes with (reference manual "
				"pp. 860-861): mode (standard or file, saved as the user setting hrtf.mode) and file (the SOFA file "
				"whose measurements file mode plays, as an absolute path, saved as hrtf.file; an empty path forgets "
				"it), each only when given. A file that cannot be read, or that is damaged or beyond what is read, "
				"leaves the built-in set playing and says so in error. Returns the state hrtf.get gives and "
				"announces hrtf.changed.",
				{{"type", "object"}, {"additionalProperties", false},
					{"properties", {{"mode", mode}, {"file", {{"type", "string"}}}}}},
				state, false},
			[this](CommandContext& context)
			{
				const Json& parameters = context.parameters();
				Json values = Json::object();
				if (parameters.contains("mode"))
					values["hrtf.mode"] = parameters.at("mode");
				if (parameters.contains("file"))
					values["hrtf.file"] = parameters.at("file");
				if (!values.empty())
					m_impl->engine->setSettings(context, values);
				return status();
			});
	}
}
