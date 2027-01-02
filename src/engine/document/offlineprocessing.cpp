// SPDX-License-Identifier: GPL-3.0-or-later
// Non-destructive offline processing (#141, reference manual pp. 575-598): a clip's stack of built-in processes. A job
// renders the stack from the clip's source file into a new float WAV file and clip.applyProcessing points the clip at
// it, as one undo step. The source file is never written, so removing the processes makes the clip play it again.
#include "engine/document/offlineprocessing.h"

#include "engine/analysis/analysis.h"
#include "engine/audio/fades.h"
#include "engine/audiofile/audiofile.h"
#include "engine/audiofile/resampler.h"
#include "engine/document/channelformat.h"
#include "engine/document/clipframes.h"
#include "engine/document/document.h"
#include "engine/document/extensions.h"
#include "engine/document/projectmodel.h"
#include "engine/document/serialize.h"
#include "engine/document/warp.h"
#include "engine/dsp/timestretch.h"
#include "engine/engine.h"
#include "engine/jobs/jobs.h"
#include "engine/media/backup.h"
#include "engine/plugins/hostmanager.h"
#include "engine/plugins/pluginmanager.h"
#include "engine/processors/builtinplugin.h"
#include "engine/rulepresets.h"
#include "engine/settings/usersettings.h"
#include "platform/log.h"
#include "plugin/extensions.h"
#include "plugin/remote/proxy.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <functional>
#include <initializer_list>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

namespace gnubase::engine
{
	namespace
	{
		constexpr size_t g_block = 65536;

		std::vector<std::string> processTypes()
		{
			return {"gain", "normalize", "reverse", "silence", "fadeIn", "fadeOut", "invertPhase", "dcOffset",
				"envelope", "stereoFlip", "pitchShift", "resample", "timeStretch", "cut", "delete", "insertSilence",
				"paste", "draw", "plugin"};
		}

		constexpr double g_maxPluginTailMs = 600000.0;

		// The sample editor's edits are processes of the clip, but their settings name project objects (Paste a media
		// file), so they stay out of favorites.
		bool isSampleEditorEdit(const std::string& type)
		{
			return type == "cut" || type == "delete" || type == "insertSilence" || type == "paste" || type == "draw";
		}

		std::vector<std::string> flipModes()
		{
			return {"flipLeftRight", "leftToStereo", "rightToStereo", "merge", "subtract"};
		}

		void require(bool condition, const std::string& message)
		{
			if (!condition)
				throw CommandError(message);
		}

		Json objectSchema(Json properties, const std::vector<std::string>& required = {})
		{
			return {{"type", "object"}, {"properties", std::move(properties)}, {"required", required},
				{"additionalProperties", false}};
		}

		double dbToGain(double db)
		{
			return std::pow(10.0, db / 20.0);
		}

		// Settings

		void allowOnly(const Json& settings, std::initializer_list<const char*> keys, const std::string& type)
		{
			require(settings.is_object(), "settings must be an object");
			for (auto setting = settings.begin(); setting != settings.end(); ++setting)
				require(std::find(keys.begin(), keys.end(), setting.key()) != keys.end(),
					type + " has no setting " + setting.key());
		}

		double numberSetting(const Json& settings, const char* key, double fallback, double low, double high)
		{
			if (!settings.contains(key))
				return fallback;
			const Json& value = settings.at(key);
			require(value.is_number() && value.get<double>() >= low && value.get<double>() <= high,
				std::string(key) + " must be a number from " + Json(low).dump() + " to " + Json(high).dump());
			return value.get<double>();
		}

		std::string nameSetting(
			const Json& settings, const char* key, const std::string& fallback, const std::vector<std::string>& names)
		{
			std::string name = fallback;
			if (settings.contains(key))
			{
				require(settings.at(key).is_string(), std::string(key) + " must be a string");
				name = settings.at(key).get<std::string>();
			}
			require(std::find(names.begin(), names.end(), name) != names.end(),
				std::string(key) + " must be one of " + Json(names).dump());
			return name;
		}

		bool boolSetting(const Json& settings, const char* key, bool fallback)
		{
			if (!settings.contains(key))
				return fallback;
			require(settings.at(key).is_boolean(), std::string(key) + " must be true or false");
			return settings.at(key).get<bool>();
		}

		constexpr const char* g_pointSilence = "positionSilence";

		// Where an envelope point is: in the source file, with the Insert Silence process whose silence it is in
		// when it is in one.
		OfflinePosition pointPosition(const Json& point)
		{
			OfflinePosition position{point.at("position").get<double>(), 0, 0.0};
			if (const auto silence = point.find(g_pointSilence); silence != point.end() && silence->is_object())
			{
				position.silence = silence->value("process", ObjectId{0});
				position.offset = silence->value("offset", 0.0);
			}
			return position;
		}

		void setPointPosition(Json& point, const OfflinePosition& position)
		{
			point["position"] = frameJson(position.frame);
			if (position.silence != 0)
				point[g_pointSilence] = {{"process", position.silence}, {"offset", frameJson(position.offset)}};
			else
				point.erase(g_pointSilence);
		}

		bool positionLess(const OfflinePosition& a, const OfflinePosition& b)
		{
			if (a.frame != b.frame)
				return a.frame < b.frame;
			if ((a.silence == 0) != (b.silence == 0))
				return a.silence != 0;
			if (a.silence != b.silence)
				return a.silence < b.silence;
			return a.offset < b.offset;
		}

		// The settings of a process with everything filled in, or CommandError if they don't fit the type, the audio's
		// channels or its length.
		Json normalizedSettings(
			const std::string& type, const Json& given, int channels, time::Samples length, const Project* project)
		{
			Json settings = given.is_null() ? Json::object() : given;
			if (type == "cut" || type == "delete")
			{
				allowOnly(settings, {}, type);
				return Json::object();
			}
			if (type == "insertSilence")
			{
				allowOnly(settings, {"length", "sampleRate"}, type);
				require(settings.contains("length") && settings.at("length").is_number() &&
						settings.at("length").get<double>() >= 1.0 &&
						settings.at("length").get<double>() <= static_cast<double>(time::g_maxPosition),
					"insertSilence needs length: the frames to insert");
				const double rate = numberSetting(settings, "sampleRate", 0.0, 1.0, 1e9);
				require(rate > 0.0, "insertSilence needs sampleRate");
				return {{"length", static_cast<time::Samples>(std::llround(settings.at("length").get<double>()))},
					{"sampleRate", rate}};
			}
			if (type == "paste")
			{
				allowOnly(settings, {"media"}, type);
				require(settings.contains("media") && settings.at("media").is_number_integer() &&
						settings.at("media").get<int64_t>() > 0,
					"a paste process needs the media file id: {media}");
				const auto id = settings.at("media").get<ObjectId>();
				if (project != nullptr)
					require(project->media.count(id) != 0, "no media file " + std::to_string(id));
				return {{"media", id}};
			}
			if (type == "draw")
			{
				allowOnly(settings, {"channel", "sampleRate", "samples", "length"}, type);
				require(settings.contains("channel") && settings.at("channel").is_number_integer() &&
						settings.at("channel").get<int64_t>() >= 0 && settings.at("channel").get<int64_t>() < channels,
					"draw requires a channel in the clip");
				const double rate = numberSetting(settings, "sampleRate", 0.0, 1.0, 1e9);
				require(rate > 0.0, "draw needs sampleRate");
				require(settings.contains("samples") && settings.at("samples").is_string(), "draw needs samples");
				require(settings.contains("length") && settings.at("length").is_number_integer() &&
						settings.at("length").get<int64_t>() >= 1 && settings.at("length").get<int64_t>() <= 65536,
					"draw needs length: the samples drawn, 1 to 65536");
				const auto count = static_cast<size_t>(settings.at("length").get<int64_t>());
				const std::vector<float> samples = decodeSampleData(settings.at("samples").get<std::string>(), count);
				require(samples.size() == count, "draw needs one sample for each frame it replaces");
				return {{"channel", settings.at("channel").get<int64_t>()}, {"sampleRate", rate},
					{"length", settings.at("length").get<int64_t>()},
					{"samples", settings.at("samples").get<std::string>()}};
			}
			if (type == "gain")
			{
				allowOnly(settings, {"gain"}, type);
				return {{"gain", numberSetting(settings, "gain", 0.0, -50.0, 20.0)}};
			}
			if (type == "normalize")
			{
				allowOnly(settings, {"mode", "level"}, type);
				const std::string mode = nameSetting(settings, "mode", "peak", {"peak", "loudness"});
				return mode == "peak"
					? Json{{"mode", mode}, {"level", numberSetting(settings, "level", 0.0, -50.0, 0.0)}}
					: Json{{"mode", mode}, {"level", numberSetting(settings, "level", -23.0, -34.0, 0.0)}};
			}
			if (type == "fadeIn" || type == "fadeOut")
			{
				allowOnly(settings, {"shape", "points", "interpolation"}, type);
				Json fadeSettings = settings;
				if (!fadeSettings.contains("shape"))
					fadeSettings["shape"] = "linear";
				Fade fade;
				try
				{
					fade = fadeFromJson(fadeSettings);
				}
				catch (const std::invalid_argument& error)
				{
					throw CommandError(error.what());
				}
				Json normalized{{"shape", fadeShapeName(fade.shape)}};
				if (!fade.points.empty())
				{
					Json points = Json::array();
					for (const FadePoint& point : fade.points)
						points.push_back({{"position", point.position}, {"gain", point.gain}});
					normalized["points"] = std::move(points);
					normalized["interpolation"] = fadeInterpolationName(fade.interpolation);
				}
				return normalized;
			}
			if (type == "invertPhase")
			{
				allowOnly(settings, {"channels"}, type);
				const std::string which = nameSetting(settings, "channels", "all", {"all", "left", "right"});
				require(which == "all" || channels >= 2, "only stereo audio has a left and a right channel");
				return {{"channels", which}};
			}
			if (type == "stereoFlip")
			{
				allowOnly(settings, {"mode"}, type);
				require(channels == 2, "Stereo Flip needs stereo audio");
				return {{"mode", nameSetting(settings, "mode", "flipLeftRight", flipModes())}};
			}
			if (type == "envelope")
			{
				allowOnly(settings, {"points", "interpolation"}, type);
				require(
					settings.contains("points") && settings.at("points").is_array() && !settings.at("points").empty(),
					"an envelope needs points: [{position, volume, curve}]");
				std::vector<Json> points;
				for (const Json& item : settings.at("points"))
				{
					allowOnly(item, {"position", "volume", "curve", g_pointSilence}, "an envelope point");
					require(item.contains("position") && item.at("position").is_number() && item.at("position") >= 0 &&
							item.at("position") <= length,
						"a point's position must be a frame from 0 to " + std::to_string(length));
					Json point{{"position", frameJson(item.at("position").get<double>())},
						{"volume", numberSetting(item, "volume", 0.0, g_minEventVolume, 20.0)},
						{"curve", numberSetting(item, "curve", 0.0, -1.0, 1.0)}};
					if (const auto silence = item.find(g_pointSilence); silence != item.end())
					{
						require(silence->is_object(), "an envelope point's silence must be an object");
						allowOnly(*silence, {"process", "offset"}, "an envelope point's silence");
						require(silence->contains("process") && silence->at("process").is_number_integer() &&
								silence->at("process").get<int64_t>() > 0,
							"an envelope point's silence needs the Insert Silence process's id");
						require(silence->contains("offset") && silence->at("offset").is_number() &&
								silence->at("offset").get<double>() >= 0.0,
							"an envelope point's silence offset must be a frame from 0");
						point[g_pointSilence] = {{"process", silence->at("process").get<ObjectId>()},
							{"offset", frameJson(silence->at("offset").get<double>())}};
					}
					points.push_back(std::move(point));
				}
				std::stable_sort(points.begin(), points.end(),
					[](const Json& a, const Json& b) { return positionLess(pointPosition(a), pointPosition(b)); });
				Json normalized{{"points", points}};
				if (settings.contains("interpolation"))
				{
					require(settings.at("interpolation").is_string(), "interpolation must be a string");
					const std::string name = settings.at("interpolation").get<std::string>();
					require(fadeInterpolationFromName(name).has_value(),
						"interpolation must be one of " + Json(fadeInterpolationNames()).dump());
					normalized["interpolation"] = name;
				}
				return normalized;
			}
			if (type == "pitchShift")
			{
				allowOnly(settings,
					{"semitones", "cents", "timeCorrection", "preset", "formants", "window", "smear", "formantShift"},
					type);
				const std::vector<std::string> presets = dsp::stretchPresetNames();
				const dsp::SpectralSettings spectral;
				return {
					{"semitones",
						numberSetting(settings, "semitones", 0.0, -dsp::g_maxPitchSemitones, dsp::g_maxPitchSemitones)},
					{"cents", numberSetting(settings, "cents", 0.0, -100.0, 100.0)},
					{"timeCorrection", boolSetting(settings, "timeCorrection", true)},
					{"preset", nameSetting(settings, "preset", "quality", presets)},
					{"formants", boolSetting(settings, "formants", false)},
					{"window",
						numberSetting(
							settings, "window", spectral.window, dsp::g_minSpectralWindow, dsp::g_maxSpectralWindow)},
					{"smear", numberSetting(settings, "smear", spectral.smear, 0.0, 100.0)},
					{"formantShift",
						numberSetting(settings, "formantShift", 0.0, -dsp::g_maxFormantShift, dsp::g_maxFormantShift)}};
			}
			if (type == "resample")
			{
				allowOnly(settings, {"difference"}, type);
				return {{"difference", numberSetting(settings, "difference", 0.0, -90.0, 900.0)}};
			}
			if (type == "timeStretch")
			{
				allowOnly(settings, {"ratio", "preset"}, type);
				return {{"ratio",
							numberSetting(settings, "ratio", 100.0, dsp::g_minStretchRatio * 100.0,
								dsp::g_maxStretchRatio * 100.0)},
					{"preset", nameSetting(settings, "preset", "quality", dsp::stretchPresetNames())}};
			}
			if (type == "plugin")
			{
				allowOnly(settings, {"plugin", "name", "state", "parameters", "tail"}, type);
				require(settings.contains("plugin") && settings.at("plugin").is_string(),
					"a plugin process needs plugin: the plugin's id");
				const std::string plugin = settings.at("plugin").get<std::string>();
				const size_t colon = plugin.find(':');
				require(colon != std::string::npos && colon > 0 && colon + 1 < plugin.size(),
					"plugin must be \"<format>:<id>\"");
				std::string name;
				if (settings.contains("name"))
				{
					require(settings.at("name").is_string(), "name must be a string");
					name = settings.at("name").get<std::string>();
				}
				std::string state;
				if (settings.contains("state"))
				{
					require(settings.at("state").is_string(), "state must be base64");
					state = settings.at("state").get<std::string>();
					require(fromBase64(state).has_value(), "a plugin process's state must be base64");
				}
				std::vector<Json> parameters;
				if (settings.contains("parameters"))
				{
					require(settings.at("parameters").is_array(), "parameters must be an array of {parameter, value}");
					for (const Json& item : settings.at("parameters"))
					{
						allowOnly(item, {"parameter", "value"}, "a plugin parameter");
						require(item.contains("parameter") && item.at("parameter").is_number_integer() &&
								item.at("parameter").get<int64_t>() >= 0 &&
								item.at("parameter").get<int64_t>() <= 4294967295LL,
							"a plugin parameter needs parameter: the parameter id");
						require(item.contains("value") && item.at("value").is_number() &&
								std::isfinite(item.at("value").get<double>()),
							"a plugin parameter's value must be a finite number");
						parameters.push_back({{"parameter", item.at("parameter").get<int64_t>()},
							{"value", item.at("value").get<double>()}});
					}
				}
				return {{"plugin", plugin}, {"name", name}, {"state", state}, {"parameters", std::move(parameters)},
					{"tail", numberSetting(settings, "tail", 0.0, 0.0, g_maxPluginTailMs)}};
			}
			allowOnly(settings, {}, type); // reverse, silence and dcOffset have none
			return Json::object();
		}

		// A user preset of a process panel's curve (reference manual pp. 589-590): a fade's curve or an envelope's
		// curve with positions from 0 to 1 across the process's section.
		struct ProcessPreset
		{
			std::string name;
			Json rules;
		};

		Json normalizedCurvePresetSettings(const std::string& type, const Json& settings)
		{
			if (type == "fade")
			{
				Json given = settings;
				if (!given.contains("shape"))
					given["shape"] = "linear";
				return normalizedSettings("fadeIn", given, 2, 1, nullptr);
			}
			return normalizedSettings("envelope", settings, 2, 1, nullptr);
		}

		// How much longer a process that resamples its section makes it, as a change of the playback speed does; none
		// for one that doesn't resample.
		std::optional<double> resampleFactor(const std::string& type, const Json& settings)
		{
			if (type == "resample")
				return 1.0 + (settings.at("difference").get<double>() / 100.0);
			if (type == "pitchShift" && !settings.at("timeCorrection").get<bool>())
				return 1.0 /
					dsp::pitchScale(settings.at("semitones").get<double>(), settings.at("cents").get<double>());
			return std::nullopt;
		}

		time::Samples framesForMs(double milliseconds, double sampleRate)
		{
			return static_cast<time::Samples>(std::llround(milliseconds * sampleRate / 1000.0));
		}

		// How long the section of a process, frames long before it, is after it.
		time::Samples sectionLength(
			const OfflineProcess& process, time::Samples frames, double sampleRate, const OfflineMediaMap* media)
		{
			if (process.type == "cut" || process.type == "delete")
				return 0;
			if (process.type == "draw")
				return frames;
			const Json settings = Json::parse(process.settings);
			if (process.type == "plugin")
				return frames + framesForMs(settings.value("tail", 0.0), sampleRate);
			if (process.type == "insertSilence")
			{
				const auto framesToInsert = static_cast<time::Samples>(settings.at("length").get<int64_t>());
				const double sourceRate = settings.at("sampleRate").get<double>();
				return Resampler::outputLength(framesToInsert, sourceRate, sampleRate);
			}
			if (process.type == "paste")
			{
				const auto id = settings.at("media").get<ObjectId>();
				if (media == nullptr || media->count(id) == 0)
					return frames; // a missing file changes nothing in a clip's JSON; rendering refuses it
				const MediaFile& paste = media->at(id);
				return Resampler::outputLength(paste.length, paste.sampleRate, sampleRate);
			}
			time::Samples length = frames;
			if (const std::optional<double> factor = resampleFactor(process.type, settings))
				length = Resampler::outputLength(frames, 1.0, *factor);
			else if (process.type == "timeStretch")
				length = dsp::stretchedLength(frames, settings.at("ratio").get<double>() / 100.0);
			return std::max<time::Samples>(length, 1);
		}

		bool samePosition(const OfflinePosition& a, const OfflinePosition& b)
		{
			return a.frame == b.frame && a.silence == b.silence && a.offset == b.offset;
		}

		bool positionWithin(const OfflinePosition& position, double length)
		{
			return position.frame >= 0.0 && position.frame <= length && position.offset >= 0.0;
		}

		bool sectionOrdered(const OfflinePosition& start, const OfflinePosition& end, bool insertion)
		{
			if (start.frame > end.frame)
				return false;
			if (start.frame < end.frame)
				return true;
			if (start.silence == 0 && end.silence == 0)
				return insertion;
			if (start.silence == end.silence)
				return insertion ? start.offset <= end.offset : start.offset < end.offset;
			return start.silence != 0;
		}

		bool sameProcess(const OfflineProcess& a, const OfflineProcess& b)
		{
			return a.id == b.id && a.type == b.type && a.bypass == b.bypass && samePosition(a.start, b.start) &&
				samePosition(a.end, b.end) && a.settings == b.settings;
		}

		void remapPosition(OfflinePosition& position, const std::map<ObjectId, ObjectId>& ids)
		{
			if (position.silence == 0)
				return;
			if (const auto found = ids.find(position.silence); found != ids.end())
				position.silence = found->second;
		}

		// Rendering

		struct Progress
		{
			time::Samples done = 0;
			time::Samples total = 1;
			double base = 0.0;
			double span = 0.95;
		};

		// One stage: reads the stage's input file in blocks, writes its output file (32-bit float WAV, the input's
		// format), and reports progress.
		class Stage
		{
		public:
			Stage(const MediaFile& input, const std::string& output, JobContext& job, Progress& progress)
				: m_input(input), m_job(job), m_progress(progress), m_reader(AudioFileReader::open(input.path))
			{
				require(m_reader->info().channels == input.channels && m_reader->info().sampleRate == input.sampleRate,
					"the audio file's format changed");
				WriteOptions options;
				options.sampleFormat = SampleFormat::Float32;
				options.sampleRate = input.sampleRate;
				options.channels = input.channels;
				m_writer = AudioFileWriter::create(output, options);
			}

			size_t channels() const { return static_cast<size_t>(m_input.channels); }

			// Throws when the job was cancelled.
			void checkCancelled() { m_job.checkCancelled(); }

			// Frames from to to, as they are.
			void copy(time::Samples from, time::Samples to)
			{
				transform(from, to, [](float*, size_t, time::Samples) {});
			}

			// Reads count frames from at into frames, interleaved. Returns how many were read.
			size_t readFrames(time::Samples at, float* frames, size_t count)
			{
				m_job.checkCancelled();
				m_reader->seek(at);
				return m_reader->read(frames, count);
			}

			// Frames from to to, changed by change(interleaved frames, count, the clip frame of the first).
			template <typename Change> void transform(time::Samples from, time::Samples to, Change change)
			{
				m_reader->seek(from);
				std::vector<float> buffer(g_block * channels());
				for (time::Samples at = from; at < to;)
				{
					const size_t count = read(buffer, at, to);
					change(buffer.data(), count, at);
					m_writer->write(buffer.data(), count);
					at += static_cast<time::Samples>(count);
					advance(count);
				}
			}

			// Frames from to to, in reverse order.
			void reverse(time::Samples from, time::Samples to)
			{
				std::vector<float> buffer(g_block * channels());
				for (time::Samples at = to; at > from;)
				{
					const auto wanted = static_cast<size_t>(std::min<time::Samples>(g_block, at - from));
					m_job.checkCancelled();
					m_reader->seek(at - static_cast<time::Samples>(wanted));
					require(m_reader->read(buffer.data(), wanted) == wanted, "file ends before the requested range");
					for (size_t i = 0; i < wanted / 2; ++i)
						std::swap_ranges(buffer.begin() + static_cast<std::ptrdiff_t>(i * channels()),
							buffer.begin() + static_cast<std::ptrdiff_t>((i + 1) * channels()),
							buffer.begin() + static_cast<std::ptrdiff_t>((wanted - 1 - i) * channels()));
					m_writer->write(buffer.data(), wanted);
					at -= static_cast<time::Samples>(wanted);
					advance(wanted);
				}
			}

			// What a pass over frames from to to measures; the stage's output isn't touched.
			double peak(time::Samples from, time::Samples to)
			{
				double largest = 0.0;
				scan(from, to,
					[&largest](const float* frames, size_t count, size_t channels)
					{
						for (size_t i = 0; i < count * channels; ++i)
							largest = std::max(largest, static_cast<double>(std::fabs(frames[i])));
					});
				return largest;
			}

			std::vector<double> means(time::Samples from, time::Samples to)
			{
				std::vector<double> sums(channels(), 0.0);
				scan(from, to,
					[&sums](const float* frames, size_t count, size_t channels)
					{
						for (size_t i = 0; i < count; ++i)
							for (size_t c = 0; c < channels; ++c)
								sums[c] += static_cast<double>(frames[(i * channels) + c]);
					});
				for (double& sum : sums)
					sum /= static_cast<double>(to - from);
				return sums;
			}

			// The frames from to to, a vector for each channel. ponytail: all in memory, which a very long clip's
			// loudness and pitch shift need; streamed measuring and stretching if that matters.
			std::vector<std::vector<float>> channelsOf(time::Samples from, time::Samples to)
			{
				std::vector<std::vector<float>> audio(channels());
				for (auto& channel : audio)
					channel.reserve(static_cast<size_t>(to - from));
				scan(from, to,
					[&audio](const float* frames, size_t count, size_t channels)
					{
						for (size_t i = 0; i < count; ++i)
							for (size_t c = 0; c < channels; ++c)
								audio[c].push_back(frames[(i * channels) + c]);
					});
				return audio;
			}

			// Frames from to to, factor times as long: length frames. The resampler rounds its length with the rates,
			// which can make it a frame more or less; the last frame goes on for one less, as silence would click.
			void resample(time::Samples from, time::Samples to, double factor, time::Samples length)
			{
				Resampler resampler(m_input.sampleRate, m_input.sampleRate * factor, m_input.channels, g_block);
				std::vector<float> converted;
				std::vector<float> last(channels(), 0.0F);
				auto left = static_cast<size_t>(length);
				const auto flush = [&]
				{
					const size_t count = std::min(converted.size() / channels(), left);
					if (count != 0)
					{
						m_writer->write(converted.data(), count);
						const auto end = converted.begin() + static_cast<std::ptrdiff_t>(count * channels());
						last.assign(end - static_cast<std::ptrdiff_t>(channels()), end);
					}
					converted.clear();
					left -= count;
					advance(count);
				};
				scan(from, to,
					[&](const float* frames, size_t count, size_t)
					{
						resampler.process(frames, count, converted);
						flush();
					});
				resampler.finish(converted);
				flush();
				for (; left > 0; --left)
					m_writer->write(last.data(), 1);
			}

			void write(const std::vector<std::vector<float>>& audio)
			{
				const size_t frames = audio.front().size();
				std::vector<float> buffer(g_block * channels());
				for (size_t at = 0; at < frames; at += g_block)
				{
					m_job.checkCancelled();
					const size_t count = std::min(g_block, frames - at);
					for (size_t i = 0; i < count; ++i)
						for (size_t c = 0; c < channels(); ++c)
							buffer[(i * channels()) + c] = audio[c][at + i];
					m_writer->write(buffer.data(), count);
					advance(count);
				}
			}

			// Frames that something else made of the input.
			void append(const float* frames, size_t count)
			{
				m_job.checkCancelled();
				m_writer->write(frames, count);
				advance(count);
			}

			// count frames of silence.
			void silence(size_t count)
			{
				std::vector<float> zeros(std::min(g_block, count) * channels(), 0.0F);
				while (count > 0)
				{
					m_job.checkCancelled();
					const size_t written = std::min(zeros.size() / channels(), count);
					m_writer->write(zeros.data(), written);
					advance(written);
					count -= written;
				}
			}

			void close() { m_writer->close(); }

		private:
			size_t read(std::vector<float>& buffer, time::Samples at, time::Samples to)
			{
				m_job.checkCancelled();
				const auto wanted = static_cast<size_t>(std::min<time::Samples>(g_block, to - at));
				const size_t count = m_reader->read(buffer.data(), wanted);
				require(count != 0, "file ends before the requested range");
				return count;
			}

			template <typename Feed> void scan(time::Samples from, time::Samples to, Feed feed)
			{
				m_reader->seek(from);
				std::vector<float> buffer(g_block * channels());
				for (time::Samples at = from; at < to;)
				{
					const size_t count = read(buffer, at, to);
					feed(buffer.data(), count, channels());
					at += static_cast<time::Samples>(count);
				}
			}

			void advance(size_t frames)
			{
				m_progress.done += static_cast<time::Samples>(frames);
				m_job.progress(m_progress.base +
						(m_progress.span * static_cast<double>(m_progress.done) /
							static_cast<double>(m_progress.total)),
					m_input.path);
			}

			MediaFile m_input;
			JobContext& m_job;
			Progress& m_progress;
			std::unique_ptr<AudioFileReader> m_reader;
			std::unique_ptr<AudioFileWriter> m_writer;
		};

		// Writes pasted audio to stage, converted to the input's sample rate and channel format as sampleEditor.process
		// converts the clipboard.
		void writePasted(Stage& stage, const MediaFile& paste, const MediaFile& input)
		{
			const auto channels = static_cast<size_t>(paste.channels);
			const auto targetChannels = static_cast<size_t>(input.channels);
			const auto reader = AudioFileReader::open(paste.path);
			require(reader->info().channels == paste.channels && reader->info().sampleRate == paste.sampleRate,
				"the audio file's format changed");
			std::vector<float> buffer(g_block * channels);
			if (paste.sampleRate == input.sampleRate && paste.channels == input.channels)
			{
				for (time::Samples at = 0; at < paste.length;)
				{
					stage.checkCancelled();
					const auto count = static_cast<size_t>(std::min<time::Samples>(g_block, paste.length - at));
					const size_t read = reader->read(buffer.data(), count);
					require(read != 0, "file ends before the requested range");
					stage.append(buffer.data(), read);
					at += static_cast<time::Samples>(read);
				}
				return;
			}
			std::vector<float> gains =
				conversionGains(defaultFormat(paste.channels), defaultFormat(input.channels), 1.0);
			if (gains.empty())
			{
				gains.resize(channels * targetChannels, 0.0F);
				for (size_t channel = 0; channel < std::min(channels, targetChannels); ++channel)
					gains[(channel * channels) + channel] = 1.0F;
			}
			Resampler resampler(paste.sampleRate, input.sampleRate, paste.channels, g_block);
			std::vector<float> converted;
			std::vector<float> mixed;
			const auto flush = [&]
			{
				stage.checkCancelled();
				const size_t frames = converted.size() / channels;
				mixed.assign(frames * targetChannels, 0.0F);
				for (size_t out = 0; out < targetChannels; ++out)
					for (size_t in = 0; in < channels; ++in)
						if (const float gain = gains[(out * channels) + in]; gain != 0.0F)
							for (size_t frame = 0; frame < frames; ++frame)
								mixed[(frame * targetChannels) + out] += converted[(frame * channels) + in] * gain;
				if (frames != 0)
					stage.append(mixed.data(), frames);
				converted.clear();
			};
			for (time::Samples at = 0; at < paste.length;)
			{
				stage.checkCancelled();
				const auto count = static_cast<size_t>(std::min<time::Samples>(g_block, paste.length - at));
				const size_t read = reader->read(buffer.data(), count);
				require(read != 0, "file ends before the requested range");
				resampler.process(buffer.data(), read, converted);
				flush();
				at += static_cast<time::Samples>(read);
			}
			resampler.finish(converted);
			flush();
		}

		// samples stretched to count values for a Draw process whose section changed length, such as by another
		// process before it or by conforming the file.
		std::vector<float> resizedSamples(const std::vector<float>& samples, size_t count)
		{
			if (samples.size() == count)
				return samples;
			std::vector<float> resized(count, 0.0F);
			if (samples.empty())
				return resized;
			for (size_t i = 0; i < count; ++i)
			{
				const double at = count > 1
					? static_cast<double>(i) * static_cast<double>(samples.size() - 1) / static_cast<double>(count - 1)
					: 0.0;
				const auto index = static_cast<size_t>(at);
				const auto next = std::min(index + 1, samples.size() - 1);
				resized[i] = static_cast<float>(
					samples[index] + ((samples[next] - samples[index]) * (at - static_cast<double>(index))));
			}
			return resized;
		}

		constexpr uint32_t g_pluginBlock = 1024;

		// A rendering plugin's host: nothing it asks for matters while its blocks are fetched.
		class SilentPluginHost final : public plugin::Host
		{
		public:
			void requestRestart() override {}
			void requestProcess() override {}
			void requestCallback() override {}
			void* extension(std::string_view /*id*/) override { return nullptr; }
		};

		// A plugin made for one offline process. One in a host process is fetched and released on the plugin job
		// thread, and its main-thread calls run there too.
		class OfflinePlugin
		{
		public:
			OfflinePlugin(Engine& engine, const std::string& id, uint32_t channels) : m_hosts(engine.pluginHosts())
			{
				const std::optional<plugins::PluginRef> ref = engine.pluginManager().ref(id);
				if (!ref)
					throw CommandError("plugin " + id + " isn't installed");
				if (processors::findBuiltinPlugin(id) != nullptr)
				{
					m_plugin = processors::BuiltinFactory(channels).create(id, m_host);
					require(m_plugin != nullptr && m_plugin->init(), "the plugin " + id + " doesn't initialize");
					return;
				}
				m_remote = true;
				const auto load = [this, ref = *ref]
				{ m_plugin = m_hosts.loadHere(ref, &m_host, plugins::BlockDeadlines::Patient); };
				if (m_hosts.onJobThread())
					load();
				else
					m_hosts.run(load).get();
			}

			~OfflinePlugin()
			{
				if (m_plugin == nullptr)
					return;
				const auto finish = [this]
				{
					if (m_plugin != nullptr)
					{
						m_plugin->deactivate();
						m_plugin = nullptr;
					}
				};
				try
				{
					if (m_remote && !m_hosts.onJobThread())
						m_hosts.run(finish).get();
					else
						finish();
				}
				catch (const std::exception& error)
				{
					logging::warning("Offline processing: ending its plugin failed: {}", error.what());
				}
			}

			OfflinePlugin(const OfflinePlugin&) = delete;
			OfflinePlugin& operator=(const OfflinePlugin&) = delete;
			OfflinePlugin(OfflinePlugin&&) = delete;
			OfflinePlugin& operator=(OfflinePlugin&&) = delete;

			template <typename Call> void onMain(Call&& call)
			{
				if (!m_remote || m_hosts.onJobThread())
				{
					call();
					return;
				}
				m_hosts.run([&call] { call(); }).get();
			}

			plugin::Plugin& plugin() const { return *m_plugin; }

		private:
			plugins::HostManager& m_hosts;
			SilentPluginHost m_host;
			std::unique_ptr<plugin::Plugin> m_plugin;
			bool m_remote = false;
		};

		struct PluginPort
		{
			std::vector<float> samples;
			std::vector<float*> channels;
			plugin::AudioBuffer buffer;
		};

		struct PluginPorts
		{
			std::vector<PluginPort> ports;
			uint32_t main = 0;
		};

		PluginPorts allocatePluginPorts(plugin::Plugin& plugin, bool input)
		{
			PluginPorts result;
			auto* ports = plugin::extension<plugin::AudioPorts>(plugin);
			const uint32_t count = ports != nullptr ? ports->audioPortCount(input) : 0;
			result.ports.resize(count);
			bool mainFound = false;
			for (uint32_t i = 0; i < count; ++i)
			{
				plugin::AudioPortInfo info;
				require(ports->audioPortInfo(input, i, info), "the plugin's audio ports can't be read");
				if (!mainFound && (info.flags & plugin::AudioPortInfo::Main) != 0)
				{
					result.main = i;
					mainFound = true;
				}
				PluginPort& port = result.ports[i];
				port.samples.assign(size_t{info.channelCount} * g_pluginBlock, 0.0F);
				port.channels.resize(info.channelCount);
				for (uint32_t c = 0; c < info.channelCount; ++c)
					port.channels[c] = port.samples.data() + (size_t{c} * g_pluginBlock);
				port.buffer = {port.channels.data(), info.channelCount, 0};
			}
			return result;
		}

		// Renders the section start to end of the input, and any tail it makes, through a plug-in effect, skipping its
		// latency so that the audio stays in place. Calls emit for the output frames from start on.
		template <typename Emit> void renderPlugin(Engine& engine, Stage& stage, const Json& settings,
			time::Samples start, time::Samples end, time::Samples outputLength, const MediaFile& input, Emit emit)
		{
			const std::string id = settings.at("plugin").get<std::string>();
			const auto channels = static_cast<uint32_t>(stage.channels());
			const auto channelCount = static_cast<size_t>(channels);
			OfflinePlugin holder(engine, id, channels);
			plugin::Plugin& plugin = holder.plugin();
			const std::vector<uint8_t> state =
				fromBase64(settings.at("state").get<std::string>()).value_or(std::vector<uint8_t>());
			const Json& parameters = settings.at("parameters");
			plugin::EventList parameterEvents(parameters.empty() ? 0 : parameters.size(), 0, 0);
			for (const Json& item : parameters)
			{
				plugin::Event event;
				event.type = plugin::EventType::ParamValue;
				event.param = static_cast<uint32_t>(item.at("parameter").get<int64_t>());
				event.value = item.at("value").get<double>();
				static_cast<void>(parameterEvents.push(event));
			}

			PluginPorts inputs;
			PluginPorts outputs;
			uint32_t latency = 0;
			holder.onMain(
				[&]
				{
					if (!state.empty())
					{
						auto* saved = plugin::extension<plugin::State>(plugin);
						require(saved != nullptr, "the plugin " + id + " doesn't take a saved state");
						require(saved->loadState(state.data(), state.size(), plugin::StateContext::Project),
							"the plugin " + id + " doesn't take its saved state");
					}
					if (channels == 1)
						if (auto* configurable = plugin::extension<plugin::ConfigurableAudioPorts>(plugin);
							configurable != nullptr)
							static_cast<void>(
								configurable->applyAudioPortRequests({{true, 0, 1, plugin::ChannelLayout::Mono, 0},
									{false, 0, 1, plugin::ChannelLayout::Mono, 0}}));
					require(plugin.setProcessMode(plugin::ProcessMode::Offline),
						"the plugin " + id + " can't process offline");
					if (auto* params = plugin::extension<plugin::Params>(plugin); params != nullptr)
					{
						plugin::EventList ignored(64);
						params->flushParams(parameterEvents, ignored);
					}
					require(plugin.activate(input.sampleRate, 1, g_pluginBlock),
						"the plugin " + id + " can't be activated");
					if (auto* reported = plugin::extension<plugin::Latency>(plugin); reported != nullptr)
						latency = reported->latency();
					inputs = allocatePluginPorts(plugin, true);
					outputs = allocatePluginPorts(plugin, false);
				});
			require(!inputs.ports.empty(), "the plugin " + id + " has no audio input");
			require(!outputs.ports.empty(), "the plugin " + id + " has no audio output");
			require(outputs.ports[outputs.main].buffer.channelCount >= channels,
				"the plugin " + id + " doesn't play " + std::to_string(channels) + " channels");
			std::vector<plugin::AudioBuffer> inputBuffers;
			inputBuffers.reserve(inputs.ports.size());
			for (PluginPort& port : inputs.ports)
				inputBuffers.push_back({port.channels.data(), port.buffer.channelCount, 0});
			std::vector<plugin::AudioBuffer> outputBuffers;
			outputBuffers.reserve(outputs.ports.size());
			for (PluginPort& port : outputs.ports)
				outputBuffers.push_back({port.channels.data(), port.buffer.channelCount, 0});

			const time::Samples sectionFrames = end - start;
			require(outputLength >= sectionFrames, "the plugin process's output is shorter than its section");
			const time::Samples totalFeed = outputLength + static_cast<time::Samples>(latency);
			const plugin::EventList eventsIn;
			plugin::EventList eventsOut(64);
			plugin::TransportSegment segment;
			segment.transport.flags = plugin::Transport::Playing;
			const plugin::AudioBuffer* const inputArray = inputBuffers.data();
			plugin::AudioBuffer* const outputArray = outputBuffers.data();
			require(plugin.startProcessing(), "the plugin " + id + " can't start processing");
			auto skipped = static_cast<time::Samples>(latency);
			time::Samples collected = 0;
			std::vector<float> read;
			for (time::Samples fed = 0; fed < totalFeed;)
			{
				stage.checkCancelled();
				const auto count = static_cast<size_t>(std::min<time::Samples>(g_pluginBlock, totalFeed - fed));
				for (PluginPort& port : inputs.ports)
					for (uint32_t c = 0; c < port.buffer.channelCount; ++c)
						std::fill(port.channels[c], port.channels[c] + count, 0.0F);
				const time::Samples real = fed < sectionFrames
					? std::min<time::Samples>(sectionFrames - fed, static_cast<time::Samples>(count))
					: 0;
				if (real > 0)
				{
					read.resize(static_cast<size_t>(real) * channelCount);
					const size_t got = stage.readFrames(start + fed, read.data(), static_cast<size_t>(real));
					require(got == static_cast<size_t>(real), "file ends before the requested range");
					const PluginPort& main = inputs.ports[inputs.main];
					for (uint32_t c = 0; c < main.buffer.channelCount; ++c)
					{
						const size_t source = channels == 1 ? 0 : static_cast<size_t>(c);
						if (source >= channelCount)
							continue;
						for (size_t i = 0; i < static_cast<size_t>(real); ++i)
							main.channels[c][i] = read[(i * channelCount) + source];
					}
				}
				eventsOut.clear();
				segment.offset = 0;
				segment.transport.position = static_cast<int64_t>(start + fed);
				const plugin::Process process{static_cast<uint32_t>(count), static_cast<int64_t>(start + fed),
					plugin::ProcessMode::Offline, inputArray, static_cast<uint32_t>(inputBuffers.size()), outputArray,
					static_cast<uint32_t>(outputBuffers.size()), eventsIn, eventsOut, &segment, 1};
				const plugin::ProcessStatus status = plugin.process(process);
				if (status == plugin::ProcessStatus::Error)
					throw std::runtime_error("the plugin " + id + " failed while it processed the audio");
				const auto skip =
					static_cast<size_t>(std::min<time::Samples>(skipped, static_cast<time::Samples>(count)));
				skipped -= static_cast<time::Samples>(skip);
				const size_t take = std::min<size_t>(count - skip, static_cast<size_t>(outputLength - collected));
				if (take > 0)
				{
					const PluginPort& main = outputs.ports[outputs.main];
					std::vector<float> frames(take * channelCount);
					for (size_t c = 0; c < channelCount; ++c)
					{
						const uint32_t source = main.buffer.channelCount == 1 ? 0 : static_cast<uint32_t>(c);
						for (size_t i = 0; i < take; ++i)
							frames[(i * channelCount) + c] = main.channels[source][skip + i];
					}
					emit(frames.data(), take, start + collected);
					collected += static_cast<time::Samples>(take);
				}
				fed += static_cast<time::Samples>(count);
			}
			if (collected != outputLength)
				throw std::runtime_error("the plugin " + id + " stopped before the end of its section");
			plugin.stopProcessing();
		}

		// Runs one process over its section of the input. Frames before and after it pass unchanged.
		void renderStage(Engine& engine, Stage& stage, OfflineProcess& process, const MediaFile& input,
			const OfflineFrames& before, const OfflineMediaMap& media, const plugin::MusicalContent* musical)
		{
			if (process.type == g_extensionProcess) // always the whole clip
			{
				Json settings = Json::parse(process.settings);
				const std::vector<uint8_t> edits = playExtension(
					engine, settings, input,
					[&stage](const float* frames, size_t count) { stage.append(frames, count); }, musical);
				settings["state"] = toBase64(edits);
				process.settings = settings.dump();
				stage.close();
				return;
			}
			const Json settings = Json::parse(process.settings);
			const std::string& type = process.type;
			if (type == "paste")
			{
				const auto id = settings.at("media").get<ObjectId>();
				require(media.count(id) != 0, "paste process has no media file " + std::to_string(id));
			}
			const OfflineFrames::Change section = before.section(process);
			if (type == "insertSilence" ? section.length <= 0 : section.end <= section.start)
			{
				stage.copy(0, input.length);
				stage.close();
				return;
			}
			const time::Samples start = section.start;
			const time::Samples end = section.end;
			const size_t channels = stage.channels();
			const auto frameCount = static_cast<double>(end - start);
			// Multiplies each frame's channels by gain(frame in the section, count since its start).
			const auto scale = [&](const std::function<double(time::Samples)>& gain)
			{
				stage.transform(start, end,
					[&](float* frames, size_t count, time::Samples first)
					{
						for (size_t i = 0; i < count; ++i)
						{
							const auto factor = static_cast<float>(gain(first + static_cast<time::Samples>(i)));
							for (size_t c = 0; c < channels; ++c)
								frames[(i * channels) + c] *= factor;
						}
					});
			};
			stage.copy(0, start);
			if (type == "plugin")
			{
				const time::Samples tail = section.length - (end - start);
				std::vector<float> behind;
				const auto emit = [&](const float* frames, size_t count, time::Samples at)
				{
					size_t offset = 0;
					if (at < end)
					{
						const auto processed =
							static_cast<size_t>(std::min<time::Samples>(end - at, static_cast<time::Samples>(count)));
						stage.append(frames, processed);
						offset = processed;
					}
					if (offset == count)
						return;
					const time::Samples position = at + static_cast<time::Samples>(offset);
					const size_t rest = count - offset;
					size_t mixed = 0;
					if (position < input.length)
						mixed = static_cast<size_t>(
							std::min<time::Samples>(input.length - position, static_cast<time::Samples>(rest)));
					if (mixed > 0)
					{
						behind.resize(mixed * channels);
						const size_t got = stage.readFrames(position, behind.data(), mixed);
						require(got == mixed, "file ends before the requested range");
						for (size_t i = 0; i < mixed * channels; ++i)
							behind[i] += frames[(offset * channels) + i];
						stage.append(behind.data(), mixed);
					}
					if (rest > mixed)
						stage.append(frames + ((offset + mixed) * channels), rest - mixed);
				};
				renderPlugin(engine, stage, settings, start, end, section.length, input, emit);
				if (end + tail < input.length)
					stage.copy(end + tail, input.length);
				stage.close();
				return;
			}
			if (type == "cut" || type == "delete")
			{
				stage.copy(end, input.length);
				stage.close();
				return;
			}
			if (type == "insertSilence")
			{
				stage.silence(static_cast<size_t>(section.length));
				stage.copy(end, input.length);
				stage.close();
				return;
			}
			if (type == "paste")
			{
				const auto id = settings.at("media").get<ObjectId>();
				const auto found = media.find(id);
				require(found != media.end(), "paste process has no media file " + std::to_string(id));
				writePasted(stage, found->second, input);
				stage.copy(end, input.length);
				stage.close();
				return;
			}
			if (type == "draw")
			{
				const auto channel = static_cast<size_t>(settings.at("channel").get<int64_t>());
				require(channel < channels, "draw requires a channel in the clip");
				const auto count = static_cast<size_t>(settings.at("length").get<int64_t>());
				const auto length = static_cast<size_t>(end - start);
				const std::vector<float> samples =
					resizedSamples(decodeSampleData(settings.at("samples").get<std::string>(), count), length);
				stage.transform(start, end,
					[&](float* frames, size_t framesWritten, time::Samples first)
					{
						const auto offset = static_cast<size_t>(first - start);
						for (size_t i = 0; i < framesWritten && offset + i < samples.size(); ++i)
							frames[(i * channels) + channel] = samples[offset + i];
					});
				stage.copy(end, input.length);
				stage.close();
				return;
			}
			if (type == "gain")
			{
				const double gain = dbToGain(settings.at("gain").get<double>());
				scale([gain](time::Samples) { return gain; });
			}
			else if (type == "normalize")
			{
				const double level = settings.at("level").get<double>();
				double gain = 1.0;
				if (settings.at("mode") == "peak")
				{
					if (const double peak = stage.peak(start, end); peak > 0.0)
						gain = dbToGain(level) / peak;
				}
				else if (const auto loudness =
							 analysis::integratedLoudness(stage.channelsOf(start, end), input.sampleRate))
				{
					gain = dbToGain(level - *loudness); // none for audio shorter than 0.4 s: left as it is
				}
				scale([gain](time::Samples) { return gain; });
			}
			else if (type == "reverse")
			{
				stage.reverse(start, end);
			}
			else if (type == "silence")
			{
				scale([](time::Samples) { return 0.0; });
			}
			else if (type == "fadeIn" || type == "fadeOut")
			{
				const Fade curve = fadeFromJson(settings);
				if (type == "fadeIn")
					scale([&](time::Samples frame)
						{ return fadeGain(curve, static_cast<double>(frame - start) / frameCount); });
				else
					scale([&](time::Samples frame)
						{ return fadeGain(curve, 1.0 - (static_cast<double>(frame - start + 1) / frameCount)); });
			}
			else if (type == "invertPhase")
			{
				const std::string which = settings.at("channels").get<std::string>();
				const size_t only = which == "left" ? 0 : 1;
				stage.transform(start, end,
					[&](float* frames, size_t count, time::Samples)
					{
						for (size_t i = 0; i < count; ++i)
							for (size_t c = 0; c < channels; ++c)
								if (which == "all" || c == only)
									frames[(i * channels) + c] = -frames[(i * channels) + c];
					});
			}
			else if (type == "dcOffset")
			{
				const std::vector<double> offsets = stage.means(start, end);
				stage.transform(start, end,
					[&](float* frames, size_t count, time::Samples)
					{
						for (size_t i = 0; i < count; ++i)
							for (size_t c = 0; c < channels; ++c)
								frames[(i * channels) + c] =
									static_cast<float>(static_cast<double>(frames[(i * channels) + c]) - offsets[c]);
					});
			}
			else if (type == "envelope")
			{
				std::vector<GainPoint> points;
				for (const Json& point : settings.at("points"))
				{
					const OfflinePosition position = pointPosition(point);
					double at = before.fromSource(position.frame);
					if (const std::optional<double> resolved = before.resolve(position))
						at = *resolved;
					const double volume = point.at("volume").get<double>();
					points.push_back({std::llround(at), volume <= g_minEventVolume ? 0.0 : dbToGain(volume),
						point.at("curve").get<double>()});
				}
				std::stable_sort(points.begin(), points.end(),
					[](const GainPoint& a, const GainPoint& b) { return a.position < b.position; });
				const FadeInterpolation interpolation = settings.contains("interpolation")
					? fadeInterpolationFromName(settings.at("interpolation").get<std::string>())
						  .value_or(FadeInterpolation::Linear)
					: FadeInterpolation::Linear;
				scale([&points, interpolation](time::Samples frame)
					{ return curveGain(points, static_cast<double>(frame), interpolation); });
			}
			else if (type == "stereoFlip")
			{
				const std::string mode = settings.at("mode").get<std::string>();
				stage.transform(start, end,
					[&mode](float* frames, size_t count, time::Samples)
					{
						for (size_t i = 0; i < count; ++i)
						{
							float& left = frames[i * 2];
							float& right = frames[(i * 2) + 1];
							if (mode == "flipLeftRight")
								std::swap(left, right);
							else if (mode == "leftToStereo")
								right = left;
							else if (mode == "rightToStereo")
								left = right;
							else
								left = right = mode == "merge" ? (left + right) * 0.5F : (right - left) * 0.5F;
						}
					});
			}
			else if (const std::optional<double> factor = resampleFactor(type, settings))
			{
				stage.resample(start, end, *factor, section.length);
			}
			else if (type == "pitchShift" || type == "timeStretch")
			{
				dsp::StretchSettings stretch;
				stretch.channels = input.channels;
				stretch.sampleRate = input.sampleRate;
				stretch.preset = dsp::stretchPresetFromString(settings.at("preset").get<std::string>())
									 .value_or(dsp::StretchPreset::Quality);
				if (type == "timeStretch")
				{
					stretch.ratio = settings.at("ratio").get<double>() / 100.0;
				}
				else
				{
					stretch.semitones = settings.at("semitones").get<double>();
					stretch.cents = settings.at("cents").get<double>();
					stretch.preserveFormants = settings.at("formants").get<bool>();
					// Processes from before #1858 have none of these.
					stretch.spectral.window = settings.value("window", stretch.spectral.window);
					stretch.spectral.smear = settings.value("smear", stretch.spectral.smear);
					stretch.formantShift = settings.value("formantShift", 0.0);
				}
				std::vector<std::vector<float>> stretched =
					dsp::stretch(stage.channelsOf(start, end), stretch, [&stage] { stage.checkCancelled(); });
				for (std::vector<float>& channel : stretched)
					channel.resize(static_cast<size_t>(section.length), 0.0F);
				stage.write(stretched);
			}
			else
			{
				throw std::invalid_argument("unknown offline process " + type);
			}
			stage.copy(end, input.length);
			stage.close();
		}

		// Commands

		// The event that a command's sharedCopies wants a new version of the clip for, or 0 for all that play it, also
		// if only the event does.
		ObjectId newVersionFor(const Project& project, const Clip& clip, const Json& given)
		{
			const std::string sharedCopies = given.value("sharedCopies", std::string());
			require(sharedCopies != "newVersion" || given.contains("event"),
				"a new version is for one audio event: give the event");
			const bool shared = clipUsers(project, clip.id) > 1;
			require(
				!given.contains("event") || !sharedCopies.empty() || !shared, "choose sharedCopies: newVersion or all");
			return shared && sharedCopies == "newVersion" ? given.at("event").get<ObjectId>() : 0;
		}

		// Checks that a plugin process names an installed effect, and gives it its name when it has none.
		void checkPluginProcess(Engine& engine, const std::string& type, Json& settings)
		{
			if (type != "plugin")
				return;
			const std::string id = settings.at("plugin").get<std::string>();
			require(engine.pluginManager().ref(id).has_value(), "plugin " + id + " isn't installed");
			require(!engine.pluginManager().isInstrument(id), "plugin " + id + " is an instrument, not an effect");
			if (!settings.at("name").get<std::string>().empty())
				return;
			const Json entry = engine.pluginManager().entry(id);
			if (entry.is_object() && entry.contains("name") && entry.at("name").is_string())
				settings["name"] = entry.at("name");
		}

		std::vector<OfflineProcess>::iterator processOf(Clip& clip, const Json& parameters)
		{
			const auto id = parameters.at("process").get<ObjectId>();
			const auto found = std::find_if(clip.processes.begin(), clip.processes.end(),
				[id](const OfflineProcess& process) { return process.id == id; });
			require(found != clip.processes.end(),
				"clip " + std::to_string(clip.id) + " has no process " + std::to_string(id));
			return found;
		}

		Json applyProcessing(Project& project, ProjectModel& model, CommandContext& context)
		{
			const Json& parameters = context.parameters();
			require(context.internal(), "only a processing job can apply its result");
			require(!parameters.contains("revision") ||
					context.call("project.revision").at("revision") == parameters.at("revision"),
				"project changed meanwhile; process again");
			const auto found = project.clips.find(parameters.at("clip").get<ObjectId>());
			require(found != project.clips.end(), "no clip");
			if (parameters.contains("expectedMedia"))
			{
				require(found->second.media == parameters.at("expectedMedia").get<ObjectId>() &&
						extensionOf(found->second) != nullptr, // not made permanent
					"the clip changed meanwhile; edit again");
				requireEditable(project, found->second, 0);
			}
			const bool newVersion = parameters.contains("event");
			const Clip old = found->second;
			std::vector<OfflineProcess> stack;
			std::map<ObjectId, ObjectId> changedIds;
			std::map<ObjectId, ObjectId> oldIds;
			for (const Json& item : parameters.at("processes"))
			{
				OfflineProcess process = offlineProcessFromJson(item, 0);
				const ObjectId oldId = process.id;
				if (newVersion || process.id == 0)
					process.id = project.newId();
				if (oldId != 0)
				{
					changedIds[oldId] = process.id;
					oldIds[process.id] = oldId;
				}
				stack.push_back(std::move(process));
			}
			for (OfflineProcess& process : stack)
				remapOfflinePositions(process, changedIds);
			const std::vector<ObjectId> oldMedia = offlineMediaIds(old.processes);
			const std::vector<ObjectId> newMedia = offlineMediaIds(stack);
			for (const ObjectId id : newMedia)
				project.replacedMedia.erase(id);
			for (const ObjectId id : oldMedia)
				if (std::find(newMedia.begin(), newMedia.end(), id) == newMedia.end())
					project.replacedMedia.insert(id);
			const ObjectId original = old.sourceMedia != 0 ? old.sourceMedia : old.media;
			const MediaFile source = project.media.at(original);
			OfflineMediaMap refs;
			addOfflineMedia(refs, project, old.processes);
			addOfflineMedia(refs, project, stack);
			const OfflineFrames before(old.processes, source.length, source.sampleRate, &refs);
			const OfflineFrames after(stack, source.length, source.sampleRate, &refs);
			ObjectId played = original;
			if (parameters.contains("rendered"))
			{
				const Json& file = parameters.at("rendered");
				const MediaFile media{project.newId(), file.at("path").get<std::string>(),
					file.at("sampleRate").get<double>(), file.at("channels").get<int>(),
					file.at("length").get<time::Samples>(), std::nullopt};
				project.media[media.id] = media;
				context.emit("media.added", {{"media", toJson(media)}});
				played = media.id;
			}
			const ObjectId event = newVersion ? parameters.at("event").get<ObjectId>() : 0;
			const auto setStack = [&](Clip& clip)
			{
				clip.sourceMedia = stack.empty() ? 0 : original;
				clip.processes = stack;
			};
			ObjectId id = old.id;
			// After a conform, the old file can be some frames longer or shorter than its processes make it (fits).
			const time::Samples oldLength = project.media.at(old.media).length;
			if (before.sameChanges(after) && oldLength == after.length)
			{
				Clip clip = old;
				if (newVersion)
				{
					clip.id = id = project.newId();
					for (ClipRegion& region : clip.regions)
						region.id = project.newId();
				}
				project.replacedMedia.insert(clip.media); // the last rendering, or the original, which stays the source
				clip.media = played;
				setStack(clip);
				project.clips[id] = clip;
				context.emit(newVersion ? "clip.added" : "clip.changed", {{"clip", toJson(project, clip)}});
				if (newVersion)
				{
					AudioEvent& changed = project.audioEvents.at(event);
					changed.clip = id;
					context.emit("audioEvent.changed", {{"event", toJson(changed)}});
				}
			}
			else
			{
				// The audio moves inside the file, and what lies on it follows.
				const auto at = [&](double frame)
				{
					OfflinePosition position = before.toPosition(frame);
					remapPosition(position, changedIds);
					if (const std::optional<double> mapped = after.resolve(position))
						return *mapped;
					return after.fromSource(position.frame);
				};
				const auto move = [&](time::Samples frame)
				{
					return frame >= oldLength
						? after.length
						: std::min<time::Samples>(std::llround(at(static_cast<double>(frame))), after.length);
				};
				// The sections of active Cut and Delete processes of the new stack, in the old clip's frames: events
				// and hitpoints there go away instead of keeping one frame.
				std::vector<std::pair<time::Samples, time::Samples>> goneRanges;
				for (const OfflineProcess& process : stack)
				{
					if (process.bypass || (process.type != "cut" && process.type != "delete"))
						continue;
					OfflinePosition from = process.start;
					OfflinePosition to = process.end;
					for (OfflinePosition* position : {&from, &to})
						if (position->silence != 0)
							if (const auto was = oldIds.find(position->silence); was != oldIds.end())
								position->silence = was->second;
					const std::optional<double> start = before.resolve(from);
					const std::optional<double> end = before.resolve(to);
					if (!start || !end)
						continue;
					const time::Samples first = std::clamp<time::Samples>(std::llround(*start), 0, oldLength);
					const time::Samples last = std::clamp<time::Samples>(std::llround(*end), first, oldLength);
					if (last > first)
						goneRanges.emplace_back(first, last);
				}
				FrameMove moves{move, move, {}};
				if (!goneRanges.empty())
					moves.removed = [goneRanges](time::Samples frame)
					{
						return std::any_of(goneRanges.begin(), goneRanges.end(),
							[frame](const auto& range) { return frame >= range.first && frame < range.second; });
					};
				id = replaceClipMedia(project, model, context, {old.id, event, played, &moves},
					[&](Clip& clip)
					{
						std::vector<double> breaks = before.renderedBreaks();
						for (const double frame : after.breaks())
							if (frame < static_cast<double>(source.length))
								breaks.push_back(before.fromSource(frame));
						for (const double frame : after.renderedBreaks())
							if (frame < static_cast<double>(oldLength))
								breaks.push_back(before.fromSource(after.toSource(frame)));
						moveWarp(clip.warp, at, breaks, oldLength, after.length, source.sampleRate);
						setStack(clip);
					});
			}
			return {
				{"clip", id}, {"media", played}, {"processes", toJson(project, project.clips.at(id)).at("processes")}};
		}
	}

	// Processing changes what every event of the clip plays, or with a new version only that event: none of them
	// may be locked, nor on a frozen track or in a locked part.
	void requireEditable(const Project& project, const Clip& clip, ObjectId newVersion)
	{
		const auto affected = [&](const AudioEvent& event)
		{ return newVersion != 0 ? event.id == newVersion : event.clip == clip.id; };
		forEveryAudioEvent(project,
			[&](const AudioEvent& event)
			{
				if (!affected(event))
					return;
				require(!isLocked(project, event), "an audio event that plays the clip is locked");
				require(!project.trackById.at(event.track).frozen, "a track that plays the clip is frozen");
			});
		forEveryEventAndPart(
			project, [](const auto&, bool) {},
			[&](const AudioPart& part, bool)
			{
				if (part.lock)
					forEveryAudioEvent(project,
						[&](const AudioEvent& event)
						{
							require(!affected(event) || event.part != part.id,
								"an audio part that plays the clip is locked");
						});
			},
			[](const auto&, bool) {});
	}

	const Clip& clipOf(const Project& project, const Json& parameters)
	{
		require(parameters.contains("clip") != parameters.contains("event"),
			"give a clip, or an audio event that plays it");
		if (parameters.contains("event"))
		{
			const auto event = project.audioEvents.find(parameters.at("event").get<ObjectId>());
			require(event != project.audioEvents.end(), "no audio event " + parameters.at("event").dump());
			return project.clips.at(event->second.clip);
		}
		const auto id = parameters.at("clip").get<ObjectId>();
		const auto found = project.clips.find(id);
		require(found != project.clips.end(), "no clip " + std::to_string(id));
		return found->second;
	}

	void remapOfflinePositions(OfflineProcess& process, const std::map<ObjectId, ObjectId>& ids)
	{
		remapPosition(process.start, ids);
		remapPosition(process.end, ids);
		if (process.type != "envelope")
			return;
		Json settings = Json::parse(process.settings, nullptr, false);
		if (settings.is_discarded() || !settings.is_object() || !settings.contains("points") ||
			!settings.at("points").is_array())
			return;
		bool changed = false;
		for (Json& point : settings.at("points"))
		{
			const auto silence = point.find(g_pointSilence);
			if (silence == point.end() || !silence->is_object() || !silence->contains("process"))
				continue;
			const auto found = ids.find(silence->at("process").get<ObjectId>());
			if (found == ids.end())
				continue;
			silence->at("process") = found->second;
			changed = true;
		}
		if (changed)
			process.settings = settings.dump();
	}

	MediaFile renderProcesses(Engine& engine, JobContext& job, const MediaFile& source,
		std::vector<OfflineProcess>& stack, const std::filesystem::path& folder, std::vector<std::string>& written,
		const std::map<ObjectId, MediaFile>& media, double progressBase, double progressSpan,
		const OfflineRenderPrefix* rendered, const plugin::MusicalContent* musical)
	{
		const std::vector<OfflineProcess> done =
			rendered != nullptr ? rendered->processes : std::vector<OfflineProcess>{};
		OfflineFrames lengths(done, source.length, source.sampleRate, &media);
		Progress progress{0, 0, progressBase, progressSpan};
		const size_t first = done.size();
		for (size_t i = first; i < stack.size(); ++i)
		{
			if (stack[i].bypass)
				continue;
			lengths.add(stack[i]);
			progress.total += lengths.length;
		}
		progress.total = std::max<time::Samples>(progress.total, 1);
		MediaFile current = rendered != nullptr ? rendered->media : source;
		job.progress(progressBase, current.path);
		OfflineFrames before(done, source.length, source.sampleRate, &media);
		for (size_t i = first; i < stack.size(); ++i)
		{
			OfflineProcess& process = stack[i];
			if (process.bypass)
				continue;
			job.checkCancelled();
			std::filesystem::create_directories(folder);
			MediaFile next = source;
			next.path = createFreeFile(folder, "Processed.wav").u8string();
			written.push_back(next.path);
			{
				Stage stage(current, next.path, job, progress);
				renderStage(engine, stage, process, current, before, media, musical);
			}
			before.add(process);
			next.length = before.length;
			if (written.size() > 1)
			{
				removeFiles({written.front()});
				written.erase(written.begin());
			}
			current = next;
		}
		job.checkCancelled();
		return current;
	}

	Json renderForClip(Engine& engine, JobContext& job, const MediaFile& source, std::vector<OfflineProcess> stack,
		const std::filesystem::path& folder, Json parameters, const std::map<ObjectId, MediaFile>& media,
		const OfflineRenderPrefix* rendered, const plugin::MusicalContent* musical, std::vector<std::string>& written,
		double progressBase, double progressSpan)
	{
		std::vector<std::string> files;
		struct Keep // also when the rendering throws
		{
			std::vector<std::string>& all;
			std::vector<std::string>& files;
			~Keep() { all.insert(all.end(), files.begin(), files.end()); }
		};
		const Keep keep{written, files};
		try
		{
			const MediaFile renderedFile = renderProcesses(
				engine, job, source, stack, folder, files, media, progressBase, progressSpan, rendered, musical);
			Json processes = Json::array();
			for (const OfflineProcess& process : stack)
				processes.push_back(toJson(process));
			parameters["processes"] = std::move(processes);
			if (!files.empty())
				parameters["rendered"] = {{"path", renderedFile.path}, {"sampleRate", renderedFile.sampleRate},
					{"channels", renderedFile.channels}, {"length", renderedFile.length}};
			return parameters;
		}
		catch (const AudioFileError& error)
		{
			throw CommandError(error.what());
		}
		catch (const std::invalid_argument& error)
		{
			throw CommandError(error.what());
		}
	}

	Json renderClip(Engine& engine, JobContext& job, const MediaFile& source, std::vector<OfflineProcess> stack,
		const std::filesystem::path& folder, Json parameters, const std::map<ObjectId, MediaFile>& media,
		const OfflineRenderPrefix* rendered, const plugin::MusicalContent* musical)
	{
		std::vector<std::string> written;
		try
		{
			return job.command("clip.applyProcessing",
				renderForClip(engine, job, source, std::move(stack), folder, std::move(parameters), media, rendered,
					musical, written));
		}
		catch (...)
		{
			removeFiles(written);
			throw;
		}
	}

	Json startProcessing(ProjectModel& model, Engine& engine, CommandContext& context, const Clip& clip,
		std::vector<OfflineProcess> stack, bool extension)
	{
		const Project& project = model.project();
		require(extension || extensionOf(project.clips.at(clip.id)) == nullptr,
			"the clip has an extension: remove it first (extension.remove) or make it permanent");
		const Json& given = context.parameters();
		const ObjectId newVersion = newVersionFor(project, clip, given);
		requireEditable(project, clip, newVersion);
		MediaFile source = project.media.at(clip.sourceMedia != 0 ? clip.sourceMedia : clip.media);
		const OfflineMediaMap media = offlineMedia(project, stack);
		const time::Samples length = OfflineFrames(stack, source.length, source.sampleRate, &media).length;
		require(length <= time::g_maxPosition, "the processed clip exceeds the maximum length");
		require(length > 0, "the processing leaves no audio");
		const bool render =
			std::any_of(stack.begin(), stack.end(), [](const OfflineProcess& process) { return !process.bypass; });
		std::filesystem::path folder;
		if (render)
		{
			folder = model.writeFolder();
			require(!folder.empty(), "there is no folder for the processed audio: save the project first");
		}
		std::optional<OfflineRenderPrefix> prefix = renderedPrefix(project, clip, stack, source, media);
		const plugin::MusicalContent musical =
			musicalContentOf(project, clipStartSeconds(project, clip.id, given.value("event", ObjectId{0})));
		Json parameters = {{"clip", clip.id}, {"revision", context.call("project.revision").at("revision")}};
		if (newVersion != 0)
			parameters["event"] = newVersion;
		return engine.startJob("clip.process",
			[&engine, source = std::move(source), stack = std::move(stack), folder = std::move(folder),
				parameters = std::move(parameters), media, prefix = std::move(prefix), musical](JobContext& job)
			{
				return renderClip(
					engine, job, source, stack, folder, parameters, media, prefix ? &*prefix : nullptr, &musical);
			});
	}

	std::optional<OfflineRenderPrefix> renderedPrefix(const Project& project, const Clip& clip,
		const std::vector<OfflineProcess>& stack, const MediaFile& source, const OfflineMediaMap& media)
	{
		const size_t count = clip.processes.size();
		if (stack.size() <= count)
			return std::nullopt;
		if (!std::equal(clip.processes.begin(), clip.processes.end(), stack.begin(), sameProcess))
			return std::nullopt;
		const auto played = project.media.find(clip.media);
		if (played == project.media.end())
			return std::nullopt;
		const OfflineFrames before(clip.processes, source.length, source.sampleRate, &media);
		if (played->second.sampleRate != source.sampleRate || played->second.channels != source.channels ||
			played->second.length != before.length)
			return std::nullopt;
		const bool renders = std::any_of(stack.begin() + static_cast<std::ptrdiff_t>(count), stack.end(),
			[](const OfflineProcess& process) { return !process.bypass; });
		if (!renders)
			return std::nullopt;
		return OfflineRenderPrefix{clip.processes, played->second};
	}

	OfflineFrames::OfflineFrames(const std::vector<OfflineProcess>& processes, time::Samples sourceLength, double rate,
		const OfflineMediaMap* referencedMedia)
		: length(sourceLength), sourceSampleRate(rate), media(referencedMedia)
	{
		for (const OfflineProcess& process : processes)
			if (!process.bypass)
				add(process);
	}

	void OfflineFrames::add(const OfflineProcess& process)
	{
		if (process.type == g_extensionProcess)
			return; // an extension renders the whole input at its existing length
		Change change = section(process);
		if (process.type == "plugin")
		{
			// A plug-in effect's tail mixes with the audio behind its section and grows the clip only by the frames
			// that go past its end, which are appended there like an inserted silence.
			const time::Samples tail = change.length - (change.end - change.start);
			if (tail > 0)
			{
				const time::Samples grown = std::max<time::Samples>(length, change.end + tail);
				if (grown > length)
				{
					changes.push_back({length, length, grown - length, 0});
					length = grown;
				}
			}
			return;
		}
		if (change.length == change.end - change.start)
			return;
		change.process = process.id;
		changes.push_back(change);
		length += change.length - (change.end - change.start);
	}

	OfflineFrames::Change OfflineFrames::section(const OfflineProcess& process) const
	{
		if (length <= 0)
			return {0, 0, 0};
		// A position whose Insert Silence process isn't before this one stays on its source frame, as applyProcessing
		// and the clip's JSON do.
		const auto at = [this](const OfflinePosition& position)
		{
			const std::optional<double> frame = resolve(position);
			return frame ? *frame : fromSource(position.frame);
		};
		const double startPosition = at(process.start);
		if (process.type == "insertSilence")
		{
			const time::Samples start = std::clamp<time::Samples>(std::llround(startPosition), 0, length);
			return {start, start, sectionLength(process, 0, sourceSampleRate, media)};
		}
		const double endPosition = at(process.end);
		if (endPosition <= startPosition)
			return {0, 0, 0}; // the processes before it took the section away
		const time::Samples start = std::clamp<time::Samples>(std::llround(startPosition), 0, length - 1);
		const time::Samples end = std::clamp<time::Samples>(std::llround(endPosition), start + 1, length);
		return {start, end, sectionLength(process, end - start, sourceSampleRate, media)};
	}

	std::optional<double> OfflineFrames::resolve(const OfflinePosition& position) const
	{
		const auto forward = [](const Change& change, double frame)
		{
			const auto start = static_cast<double>(change.start);
			if (change.insertion())
				return frame >= start ? frame + static_cast<double>(change.length) : frame;
			const auto end = static_cast<double>(change.end);
			if (frame >= end)
				return frame + static_cast<double>(change.length) - (end - start);
			if (frame > start)
				return start + ((frame - start) * change.ratio());
			return frame;
		};
		if (position.silence == 0)
			return fromSource(position.frame);
		for (size_t i = 0; i < changes.size(); ++i)
		{
			const Change& change = changes[i];
			if (!change.insertion() || change.process != position.silence)
				continue;
			double frame = static_cast<double>(change.start) +
				std::clamp(position.offset, 0.0, static_cast<double>(change.length));
			for (size_t j = i + 1; j < changes.size(); ++j)
				frame = forward(changes[j], frame);
			return frame;
		}
		return std::nullopt;
	}

	OfflinePosition OfflineFrames::toPosition(double frame) const
	{
		for (size_t i = changes.size(); i > 0; --i)
		{
			const Change& change = changes[i - 1];
			const auto start = static_cast<double>(change.start);
			const auto now = static_cast<double>(change.length);
			if (change.insertion())
			{
				if (frame >= start + now)
				{
					frame -= now;
					continue;
				}
				if (frame >= start)
					return {toSource(start, i - 1), change.process, change.process != 0 ? frame - start : 0.0};
				continue;
			}
			if (frame >= start + now)
				frame += static_cast<double>(change.end - change.start) - now;
			else if (frame > start)
				frame = start + ((frame - start) / change.ratio());
		}
		return {frame, 0, 0.0};
	}

	double OfflineFrames::fromSource(double frame) const
	{
		for (const Change& change : changes)
		{
			const auto start = static_cast<double>(change.start);
			if (change.insertion())
			{
				if (frame >= start)
					frame += static_cast<double>(change.length);
				continue;
			}
			const auto end = static_cast<double>(change.end);
			if (frame >= end)
				frame += static_cast<double>(change.length) - (end - start);
			else if (frame > start)
				frame = start + ((frame - start) * change.ratio());
		}
		return frame;
	}

	double OfflineFrames::toSource(double frame) const
	{
		return toSource(frame, changes.size());
	}

	double OfflineFrames::toSource(double frame, size_t count) const
	{
		for (size_t i = count; i > 0; --i)
		{
			const Change& change = changes[i - 1];
			const auto start = static_cast<double>(change.start);
			const auto now = static_cast<double>(change.length);
			if (change.insertion())
			{
				if (frame >= start + now)
					frame -= now;
				else if (frame > start)
					frame = start;
				continue;
			}
			if (frame >= start + now)
				frame += static_cast<double>(change.end - change.start) - now;
			else if (frame > start)
				frame = start + ((frame - start) / change.ratio());
		}
		return frame;
	}

	std::vector<double> OfflineFrames::breaks() const
	{
		std::vector<double> frames;
		for (size_t i = 0; i < changes.size(); ++i)
			for (const time::Samples frame : {changes[i].start, changes[i].end})
				frames.push_back(toSource(static_cast<double>(frame), i));
		return frames;
	}

	std::vector<double> OfflineFrames::renderedBreaks() const
	{
		const auto forward = [this](double frame, size_t first)
		{
			for (size_t j = first; j < changes.size(); ++j)
			{
				const Change& change = changes[j];
				const auto start = static_cast<double>(change.start);
				if (change.insertion())
				{
					if (frame >= start)
						frame += static_cast<double>(change.length);
					continue;
				}
				const auto end = static_cast<double>(change.end);
				if (frame >= end)
					frame += static_cast<double>(change.length) - (end - start);
				else if (frame > start)
					frame = start + ((frame - start) * change.ratio());
			}
			return frame;
		};
		std::vector<double> frames;
		for (size_t i = 0; i < changes.size(); ++i)
		{
			const auto start = static_cast<double>(changes[i].start);
			const auto end = start + static_cast<double>(changes[i].length);
			frames.push_back(forward(start, i + 1));
			if (end != start)
				frames.push_back(forward(end, i + 1));
		}
		return frames;
	}

	bool OfflineFrames::sameChanges(const OfflineFrames& other) const
	{
		return std::equal(changes.begin(), changes.end(), other.changes.begin(), other.changes.end(),
			[](const Change& a, const Change& b)
			{ return std::tie(a.start, a.end, a.length) == std::tie(b.start, b.end, b.length); });
	}

	bool OfflineFrames::fits(time::Samples renderedLength) const
	{
		// Each change adds the rounding of its section's start and end, which it then stretches, and of its new
		// length. A frame before the conform is up to about four after it, from 44.1 to 192 kHz.
		double slack = 0.0;
		for (const Change& change : changes)
		{
			if (change.insertion())
			{
				slack += 4.0;
				continue;
			}
			slack = ((slack + 8.0) * std::max(1.0, change.ratio())) + 4.0;
		}
		return std::abs(static_cast<double>(length - renderedLength)) <= slack;
	}

	bool isOfflineProcessType(const std::string& type)
	{
		const std::vector<std::string> types = processTypes();
		return type == g_extensionProcess || std::find(types.begin(), types.end(), type) != types.end();
	}

	std::string normalizedOfflineSettings(const std::string& type, const std::string& settings, int channels,
		time::Samples length, const Project* project)
	{
		if (type == g_extensionProcess)
			return normalizedExtensionSettings(Json::parse(settings)).dump();
		return normalizedSettings(type, Json::parse(settings), channels, length, project).dump();
	}

	std::vector<ObjectId> offlineMediaIds(const std::vector<OfflineProcess>& processes)
	{
		std::vector<ObjectId> ids;
		for (const OfflineProcess& process : processes)
		{
			if (process.type != "paste")
				continue;
			const Json settings = Json::parse(process.settings, nullptr, false);
			if (!settings.is_discarded() && settings.is_object() && settings.contains("media") &&
				settings.at("media").is_number_integer())
				ids.push_back(settings.at("media").get<ObjectId>());
		}
		return ids;
	}

	OfflineMediaMap offlineMedia(const Project& project, const std::vector<OfflineProcess>& processes)
	{
		OfflineMediaMap media;
		addOfflineMedia(media, project, processes);
		return media;
	}

	void addOfflineMedia(OfflineMediaMap& media, const Project& project, const std::vector<OfflineProcess>& processes)
	{
		for (const ObjectId id : offlineMediaIds(processes))
			if (const auto found = project.media.find(id); found != project.media.end())
				media[id] = found->second;
	}

	std::string encodeSampleData(const std::vector<float>& samples)
	{
		std::vector<uint8_t> bytes(samples.size() * sizeof(float));
		for (size_t i = 0; i < samples.size(); ++i)
		{
			uint32_t bits = 0;
			std::memcpy(&bits, &samples[i], sizeof(bits));
			bytes[(i * 4) + 0] = static_cast<uint8_t>(bits & 0xFFU);
			bytes[(i * 4) + 1] = static_cast<uint8_t>((bits >> 8U) & 0xFFU);
			bytes[(i * 4) + 2] = static_cast<uint8_t>((bits >> 16U) & 0xFFU);
			bytes[(i * 4) + 3] = static_cast<uint8_t>((bits >> 24U) & 0xFFU);
		}
		return toBase64(bytes);
	}

	std::vector<float> decodeSampleData(const std::string& text, size_t samples)
	{
		std::vector<uint8_t> bytes;
		if (const std::optional<std::vector<uint8_t>> decoded = fromBase64(text))
			bytes = *decoded;
		else
			throw CommandError("samples must be base64");
		require(bytes.size() == samples * sizeof(float), "samples must be " + std::to_string(samples) + " floats");
		std::vector<float> result(samples, 0.0F);
		for (size_t i = 0; i < samples; ++i)
		{
			const auto* p = bytes.data() + (i * 4);
			const uint32_t bits = static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8U) |
				(static_cast<uint32_t>(p[2]) << 16U) | (static_cast<uint32_t>(p[3]) << 24U);
			std::memcpy(&result[i], &bits, sizeof(bits));
		}
		return result;
	}

	namespace
	{
		constexpr size_t g_favoriteBanks = 4;
		constexpr size_t g_maxFavorites = 36;

		Json favoriteProcessSchema()
		{
			return {{"type", "object"},
				{"properties",
					{{"type", {{"type", "string"}}}, {"settings", {{"type", "object"}}},
						{"sampleRate", {{"type", "number"}, {"exclusiveMinimum", 0}}}}},
				{"required", Json::array({"type", "settings"})}, {"additionalProperties", false}};
		}

		Json favoriteSchema()
		{
			const Json process = favoriteProcessSchema();
			return {{"type", "object"},
				{"properties",
					{{"id", {{"type", "integer"}}}, {"bank", {{"type", "integer"}}}, {"name", {{"type", "string"}}},
						{"processes", {{"type", "array"}, {"items", process}}}}},
				{"required", Json::array({"id", "bank", "name", "processes"})}, {"additionalProperties", false}};
		}

		Json favoriteProcessesOf(const Json& parameters)
		{
			require(parameters.contains("processes") && parameters.at("processes").is_array(), "give processes");
			const Json& given = parameters.at("processes");
			Json processes = Json::array();
			for (const Json& item : given)
			{
				require(item.is_object() && item.contains("type") && item.at("type").is_string(),
					"each process needs a type");
				const std::string type = item.at("type").get<std::string>();
				require(type != g_extensionProcess && isOfflineProcessType(type), "unknown offline process " + type);
				require(!isSampleEditorEdit(type), "a favorite cannot hold the sample editor edit " + type);
				const Json settings = item.value("settings", Json::object());
				require(settings.is_object(), "a process's settings must be an object");
				Json entry = {{"type", type}, {"settings", settings}};
				if (item.contains("sampleRate"))
				{
					const double rate = item.at("sampleRate").get<double>();
					require(rate > 0.0, "sampleRate must be positive");
					entry["sampleRate"] = rate;
				}
				processes.push_back(std::move(entry));
			}
			require(!processes.empty(), "a favorite needs at least one process");
			return processes;
		}

		Json modifyFavorites(Engine& engine, CommandContext& context, const std::function<void(Json&)>& edit)
		{
			try
			{
				return engine.modifySetting(context, settings::g_editingOfflineProcessingFavorites.name,
					[&edit](const Json& value)
					{
						Json list = value.is_array() ? value : Json::array();
						edit(list);
						return list;
					});
			}
			catch (const settings::SettingsError& error)
			{
				throw CommandError(std::string("cannot save the offline processing favorites: ") + error.what());
			}
		}

		Json& favoriteOf(Json& favorites, const Json& parameters)
		{
			require(parameters.contains("id"), "give id");
			const auto id = parameters.at("id").get<int64_t>();
			const auto found = std::find_if(favorites.begin(), favorites.end(),
				[id](const Json& item) { return item.value("id", int64_t{0}) == id; });
			require(found != favorites.end(), "no favorite " + std::to_string(id));
			return *found;
		}
	}

	void registerOfflineProcessingCommands(ProjectModel& model, Engine& engine)
	{
		const Json integer = {{"type", "integer"}};
		const Json number = {{"type", "number"}};
		const Json boolean = {{"type", "boolean"}};
		const Json processJson = {{"type", "object"}};
		const Json jobResult = objectSchema({{"job", Jobs::schema()}}, {"job"});
		const std::string settingsText =
			"settings by type (what isn't given has its default): gain {gain: dB, -50 to 20, 0}; normalize {mode: "
			"peak or loudness, level: dBFS -50 to 0 (0) or LUFS -34 to 0 (-23); loudness leaves audio shorter than "
			"0.4 s as it is}; reverse, silence and dcOffset have none; fadeIn and fadeOut {shape: a fade shape "
			"name, linear; points: [{position from 0 to 1, gain from 0 to 1}] and interpolation: spline, "
			"dampedSpline or linear, as audioEvent.setFades has a fade's curve}; invertPhase {channels: all, left "
			"or right}; envelope {points: [{position: clip frame, volume: dB, curve: -1 to 1}], the clip's gain "
			"along them, and interpolation: linear (the default, with the points' curve bends), spline or "
			"dampedSpline, drawn through the points' gains}; stereoFlip {mode: flipLeftRight, "
			"leftToStereo, rightToStereo, merge (the mean) or subtract (half of right minus left)}; pitchShift "
			"{semitones, cents, timeCorrection: true keeps the length, false changes it with the pitch as another "
			"playback speed does, preset: a stretch preset name, formants: keeps the spectral envelope, window, "
			"smear and formantShift: as in media.stretch; all from preset on count with time correction}; resample "
			"{difference: how much higher the new sample rate is, in percent of "
			"the file's, -90 to 900: a higher one plays longer and lower}; timeStretch {ratio: the new length in "
			"percent, 10 to 1000, 100; preset}; cut and delete have none; insertSilence {length: frames to insert, "
			"sampleRate}; paste {media: the id of a media file whose audio replaces its section}; draw {channel, "
			"sampleRate, samples: base64 of 32-bit little-endian floats, length}; plugin {plugin: the id of an "
			"installed plug-in effect (see plugins.get), name, state: base64 of its saved state, parameters: "
			"[{parameter, value}] set on top of the state before the effect activates, tail: milliseconds of tail "
			"the effect adds after its section, mixed with the audio behind it and growing the clip only by what goes "
			"past its end, 0 to 600000, only for plug-in effects}. ";
		const std::string jobText =
			"Renders the clip's processes, in order, from its source file into one new 32-bit float WAV file in the "
			"media folder (the folder of recordings for a project without a file: save it first if there is none) "
			"as a cancellable job; the source file is never written. Returns a job; its result has clip, media (the "
			"file the clip plays now) and processes. One undo step. Give the clip, whose shared copies are processed "
			"together, or an audio event that plays it. With an event, sharedCopies is required when another event, "
			"sampler track or drum pad uses the clip (reference manual pp. 387-388, 575): newVersion gives this "
			"event a new version of the clip with the processing, whose id is the result's clip and whose processes "
			"have ids of their own; all processes the clip for all its users. In a shared copy of an audio part, the "
			"event's counterparts in the other copies get the new version too. The clip's only user keeps it, also "
			"with "
			"newVersion. A locked event or part or a frozen "
			"track refuses the processing when it plays the clip, or with newVersion only when it is the event's own: "
			"counterparts change also in a locked part or on a frozen track. When the clip's length changes, by "
			"resample, timeStretch or a pitch shift without time correction, the events that play the clip, its "
			"regions, hitpoints, fades, snap points, volume curves and warp follow the audio, and the events lose "
			"their quantize origins. A plug-in effect's tail mixes with the audio behind its section and grows the "
			"clip only by the frames that go past its end; events that end at the clip's end grow with it. A process "
			"in the project has its start, end and envelope points in frames of the source "
			"file, fractions of one inside stretched audio, so it stays on its audio whatever the others do; in an "
			"inserted silence a position also names that Insert Silence process and its offset (startSilence, "
			"endSilence, positionSilence); clipStart and clipEnd are where its section is in the clip as it plays now, "
			"inputLength and outputLength how many frames long it is in the audio the process gets and after the "
			"process. A change of the project while the job runs makes it fail. Emits media.added and clip.changed, or "
			"for a new version clip.added and "
			"audioEvent.changed. Not usable inside history.transaction. ";
		const Json sharedCopies = {{"type", "string"}, {"enum", {"newVersion", "all"}}};

		model.addEdit(engine,
			{"clip.applyProcessing", 1,
				"Internal offline processing job edit: makes processes the clip's stack and the rendered file the "
				"clip's "
				"media at revision, or while the clip still plays expectedMedia, or with event those of a new version "
				"of "
				"the clip for that event. Engine-posted work only; clients use clip.addProcess and its siblings.",
				objectSchema({{"clip", integer}, {"event", integer}, {"revision", integer}, {"expectedMedia", integer},
								 {"processes", {{"type", "array"}}}, {"rendered", {{"type", "object"}}}},
					{"clip", "processes"}),
				objectSchema({{"clip", integer}, {"media", integer}, {"processes", {{"type", "array"}}}},
					{"clip", "media", "processes"}),
				false},
			"Offline processing",
			[&model](Project& project, CommandContext& context) { return applyProcessing(project, model, context); });

		engine.registerCommand(
			{"clip.addProcess", 1,
				"Adds a built-in audio process or a plug-in effect to a clip's offline processing (reference "
				"manual pp. 575-598) at index (default: the end of the stack, whose processes run in order on the "
				"clip's original audio). type: " +
					Json(processTypes()).dump() + "; " + settingsText +
					"start and end, in frames of the clip as it plays now, are the section it works on (default: the "
					"whole clip, or with event the part of the clip that the event plays); so are an envelope's "
					"points. "
					"With event, extend adds that many milliseconds on both sides of the event's borders, limited to "
					"the clip (reference manual pp. 585-586); extend and a plug-in effect's tail can't be used "
					"together. " +
					jobText,
				objectSchema({{"clip", integer}, {"event", integer}, {"sharedCopies", sharedCopies},
								 {"type", {{"type", "string"}, {"enum", processTypes()}}}, {"settings", processJson},
								 {"start", integer}, {"end", integer}, {"extend", number}, {"index", integer}},
					{"type"}),
				jobResult, false},
			[&model, &engine](CommandContext& context)
			{
				const Json& parameters = context.parameters();
				const Project& project = model.project();
				const Clip& clip = clipOf(project, parameters);
				const MediaFile& media = project.media.at(clip.media);
				OfflineProcess process;
				process.type = parameters.at("type").get<std::string>();
				const AudioEvent* event = nullptr;
				if (parameters.contains("event"))
					event = &project.audioEvents.at(parameters.at("event").get<ObjectId>());
				const bool hasExtend = parameters.contains("extend");
				require(!hasExtend || event != nullptr, "extend needs an audio event: give event");
				require(!hasExtend || (!parameters.contains("start") && !parameters.contains("end")),
					"give either extend or start and end, not both");
				time::Samples start = event != nullptr ? event->offset : 0;
				time::Samples end = event != nullptr ? event->offset + event->length : media.length;
				if (parameters.contains("start"))
					start = parameters.at("start").get<time::Samples>();
				if (parameters.contains("end"))
					end = parameters.at("end").get<time::Samples>();
				if (hasExtend)
				{
					const double milliseconds = parameters.at("extend").get<double>();
					require(std::isfinite(milliseconds) && milliseconds >= 0.0 && milliseconds <= g_maxPluginTailMs,
						"extend must be a number of milliseconds from 0 to 600000");
					const time::Samples frames = framesForMs(milliseconds, media.sampleRate);
					start = std::max<time::Samples>(0, event->offset - frames);
					end = std::min<time::Samples>(media.length, event->offset + event->length + frames);
				}
				const bool insertion = process.type == "insertSilence";
				require(start >= 0 && (insertion ? start <= end : start < end) && end <= media.length,
					"start and end must be within the clip (0 to " + std::to_string(media.length) +
						"), start before end");
				const MediaFile& source = project.media.at(clip.sourceMedia != 0 ? clip.sourceMedia : clip.media);
				const OfflineMediaMap mediaFiles = offlineMedia(project, clip.processes);
				const OfflineFrames frames(clip.processes, source.length, source.sampleRate, &mediaFiles);
				const auto toPosition = [&](double frame)
				{
					const auto whole = static_cast<double>(source.length);
					if (frame >= static_cast<double>(media.length))
						return OfflinePosition{whole, 0, 0.0};
					OfflinePosition position = frames.toPosition(frame);
					if (position.silence == 0)
						position.frame = std::min(position.frame, whole);
					return position;
				};
				process.start = toPosition(static_cast<double>(start));
				process.end = toPosition(static_cast<double>(end));
				Json settings = normalizedSettings(
					process.type, parameters.value("settings", Json::object()), media.channels, media.length, &project);
				checkPluginProcess(engine, process.type, settings);
				const bool tailed = hasExtend && process.type == "plugin" && settings.at("tail").get<double>() > 0.0 &&
					parameters.at("extend").get<double>() > 0.0;
				require(!tailed, "a tail and an extended process range can't be used together");
				if (process.type == "envelope")
				{
					std::vector<Json> points;
					for (const Json& item : settings.at("points"))
					{
						Json point = item;
						setPointPosition(point, toPosition(point.at("position").get<double>()));
						points.push_back(std::move(point));
					}
					std::stable_sort(points.begin(), points.end(),
						[](const Json& a, const Json& b) { return positionLess(pointPosition(a), pointPosition(b)); });
					settings["points"] = std::move(points);
				}
				process.settings = settings.dump();
				std::vector<OfflineProcess> stack = clip.processes;
				const auto index = parameters.value("index", static_cast<int64_t>(stack.size()));
				require(index >= 0 && index <= static_cast<int64_t>(stack.size()),
					"index must be from 0 to " + std::to_string(stack.size()));
				stack.insert(stack.begin() + index, std::move(process));
				return startProcessing(model, engine, context, clip, std::move(stack));
			});

		engine.registerCommand(
			{"clip.setProcess", 1,
				"Changes a process of a clip's offline processing (reference manual pp. 586-587): its settings (all "
				"of them: what isn't given has its default), the section it works on with start and end, or bypass, "
				"which plays the clip without it. start, end and an envelope's points are in frames of the source "
				"file, as the process has them in the project. " +
					settingsText + jobText,
				objectSchema(
					{{"clip", integer}, {"event", integer}, {"sharedCopies", sharedCopies}, {"process", integer},
						{"settings", processJson}, {"start", number}, {"end", number}, {"bypass", boolean}},
					{"process"}),
				jobResult, false},
			[&model, &engine](CommandContext& context)
			{
				const Json& parameters = context.parameters();
				Clip clip = clipOf(model.project(), parameters);
				const MediaFile& media =
					model.project().media.at(clip.sourceMedia != 0 ? clip.sourceMedia : clip.media);
				OfflineProcess& process = *processOf(clip, parameters);
				process.bypass = parameters.value("bypass", process.bypass);
				if (parameters.contains("start"))
					process.start = OfflinePosition{parameters.at("start").get<double>(), 0, 0.0};
				if (parameters.contains("end"))
					process.end = OfflinePosition{parameters.at("end").get<double>(), 0, 0.0};
				const bool insertion = process.type == "insertSilence";
				require(positionWithin(process.start, static_cast<double>(media.length)) &&
						positionWithin(process.end, static_cast<double>(media.length)) &&
						sectionOrdered(process.start, process.end, insertion),
					"start and end must be within the source file (0 to " + std::to_string(media.length) +
						"), start before end");
				if (parameters.contains("settings"))
				{
					Json settings = normalizedSettings(
						process.type, parameters.at("settings"), media.channels, media.length, &model.project());
					checkPluginProcess(engine, process.type, settings);
					process.settings = settings.dump();
				}
				return startProcessing(model, engine, context, clip, clip.processes);
			});

		engine.registerCommand(
			{"clip.removeProcess", 1,
				"Removes a process from a clip's offline processing, or with all, every one: the audio is then as if "
				"the process had never been added; without processes the clip plays its original file again, "
				"bit for bit (reference manual p. 587). " +
					jobText,
				objectSchema({{"clip", integer}, {"event", integer}, {"sharedCopies", sharedCopies},
					{"process", integer}, {"all", boolean}}),
				jobResult, false},
			[&model, &engine](CommandContext& context)
			{
				const Json& parameters = context.parameters();
				Clip clip = clipOf(model.project(), parameters);
				require(parameters.contains("process") != parameters.value("all", false),
					"give a process to remove, or all");
				if (parameters.contains("process"))
				{
					clip.processes.erase(processOf(clip, parameters));
				}
				else
				{
					require(!clip.processes.empty(), "the clip has no offline processing");
					clip.processes.clear();
				}
				return startProcessing(model, engine, context, clip, clip.processes);
			});

		engine.registerCommand(
			{"clip.moveProcess", 1,
				"Moves a process of a clip's offline processing to index in the stack (reference manual p. 587): the "
				"processes run in order. " +
					jobText,
				objectSchema({{"clip", integer}, {"event", integer}, {"sharedCopies", sharedCopies},
								 {"process", integer}, {"index", integer}},
					{"process", "index"}),
				jobResult, false},
			[&model, &engine](CommandContext& context)
			{
				const Json& parameters = context.parameters();
				Clip clip = clipOf(model.project(), parameters);
				const OfflineProcess moved = *processOf(clip, parameters);
				const auto index = parameters.at("index").get<int64_t>();
				require(index >= 0 && index < static_cast<int64_t>(clip.processes.size()),
					"index must be from 0 to " + std::to_string(clip.processes.size() - 1));
				clip.processes.erase(processOf(clip, parameters));
				clip.processes.insert(clip.processes.begin() + index, moved);
				return startProcessing(model, engine, context, clip, clip.processes);
			});

		model.addEdit(engine,
			{"clip.makeProcessingPermanent", 1,
				"Makes a clip's offline processing permanent (reference manual pp. 588-589): the rendered file is "
				"the clip's file for good, the processes and the link to the original file are gone. Unless another "
				"clip uses the original file, it stays in the pool only until the project closes, and saved projects "
				"and "
				"backups leave it out. One undo step, which brings the processes back. Give the clip, or an audio "
				"event that plays it, with sharedCopies as "
				"for clip.addProcess: newVersion gives the event a clip of its own with that file and leaves the clip "
				"as "
				"it is. The extension of a track is made permanent for the track (extension.makeTrackPermanent). Emits "
				"clip.changed, or for a new version clip.added and audioEvent.changed.",
				objectSchema({{"clip", integer}, {"event", integer}, {"sharedCopies", sharedCopies}}),
				objectSchema({{"clip", integer}}, {"clip"}), false},
			"Make offline processing permanent",
			[](Project& project, CommandContext& context)
			{
				const Json& parameters = context.parameters();
				Clip clip = clipOf(project, parameters);
				require(!clip.processes.empty(), "the clip has no offline processing");
				const ObjectId event = newVersionFor(project, clip, parameters);
				requireOwnExtension(project, clip, event);
				for (const ObjectId id : offlineMediaIds(clip.processes))
					project.replacedMedia.insert(id);
				clip.processes.clear();
				project.replacedMedia.insert(clip.sourceMedia);
				clip.sourceMedia = 0;
				if (event != 0)
				{
					clip.id = project.newId();
					for (ClipRegion& region : clip.regions)
						region.id = project.newId();
				}
				project.clips[clip.id] = clip;
				context.emit(event != 0 ? "clip.added" : "clip.changed", {{"clip", toJson(project, clip)}});
				if (event != 0)
				{
					AudioEvent& changed = project.audioEvents.at(event);
					changed.clip = clip.id;
					context.emit("audioEvent.changed", {{"event", toJson(changed)}});
				}
				return Json{{"clip", clip.id}};
			});

		const Json favorite = favoriteSchema();
		engine.registerCommand(
			{"clip.favorites", 1,
				"The favorites of the offline processing window (reference manual pp. 578, 583-585): up to 36 single "
				"processes or process batches with dedicated settings on 4 banks, saved globally. Each has its id, "
				"bank, name and processes, each process a type, its settings and, for an envelope, the sample rate "
				"its points are relative to.",
				objectSchema({}),
				objectSchema({{"favorites", {{"type", "array"}, {"items", favorite}}}}, {"favorites"}), true},
			[&engine](CommandContext&)
			{
				const Json& stored = engine.setting(settings::g_editingOfflineProcessingFavorites.name);
				return Json{{"favorites", stored.is_array() ? stored : Json::array()}};
			});
		engine.registerCommand(
			{"clip.saveFavorite", 1,
				"Creates a favorite or a batch of offline processes (reference manual pp. 583-585), saved globally in "
				"the user setting editing.offlineProcessingFavorites: name and bank (0 to 3, default 0), with "
				"processes as clip.favorites lists them, each a type, its settings and optionally sampleRate. There "
				"can be 36 favorites. Emits settings.changed. Returns the favorite.",
				objectSchema(
					{{"name", {{"type", "string"}}}, {"bank", {{"type", "integer"}}},
						{"processes", {{"type", "array"}, {"minItems", 1}, {"items", favoriteProcessSchema()}}}},
					{"name", "processes"}),
				objectSchema({{"favorite", favorite}}, {"favorite"}), false},
			[&engine](CommandContext& context)
			{
				const Json& parameters = context.parameters();
				const std::string name = parameters.at("name").get<std::string>();
				require(!name.empty(), "name must not be empty");
				const auto bank = parameters.value("bank", int64_t{0});
				require(bank >= 0 && bank < static_cast<int64_t>(g_favoriteBanks), "bank must be from 0 to 3");
				const Json processes = favoriteProcessesOf(parameters);
				Json saved;
				modifyFavorites(engine, context,
					[&saved, &name, bank, &processes](Json& list)
					{
						require(list.size() < g_maxFavorites, "there are already 36 favorites");
						int64_t next = 1;
						for (const Json& item : list)
							next = std::max(next, item.value("id", int64_t{0}) + 1);
						saved = {{"id", next}, {"bank", bank}, {"name", name}, {"processes", processes}};
						list.push_back(saved);
					});
				return Json{{"favorite", saved}};
			});
		engine.registerCommand(
			{"clip.renameFavorite", 1,
				"Renames an offline processing favorite or batch (reference manual p. 583), by its id from "
				"clip.favorites. Emits settings.changed. Returns the favorite.",
				objectSchema({{"id", {{"type", "integer"}}}, {"name", {{"type", "string"}}}}, {"id", "name"}),
				objectSchema({{"favorite", favorite}}, {"favorite"}), false},
			[&engine](CommandContext& context)
			{
				const Json& parameters = context.parameters();
				const std::string name = parameters.at("name").get<std::string>();
				require(!name.empty(), "name must not be empty");
				Json renamed;
				modifyFavorites(engine, context,
					[&renamed, &parameters, &name](Json& list)
					{
						Json& item = favoriteOf(list, parameters);
						item["name"] = name;
						renamed = item;
					});
				return Json{{"favorite", renamed}};
			});
		engine.registerCommand(
			{"clip.removeFavorite", 1,
				"Removes an offline processing favorite or batch (reference manual p. 583), by its id from "
				"clip.favorites. Emits settings.changed.",
				objectSchema({{"id", {{"type", "integer"}}}}, {"id"}), objectSchema({}), false},
			[&engine](CommandContext& context)
			{
				const Json& parameters = context.parameters();
				modifyFavorites(engine, context,
					[&parameters](Json& list)
					{
						const auto id = parameters.at("id").get<int64_t>();
						const auto found = std::find_if(list.begin(), list.end(),
							[id](const Json& item) { return item.value("id", int64_t{0}) == id; });
						require(found != list.end(), "no favorite " + std::to_string(id));
						list.erase(found);
					});
				return Json::object();
			});

		static const std::vector<ProcessPreset> noProcessPresets;
		static const settings::Format processPresetsFormat{"offline-process-presets", 1,
			{{"clip.processPresets", "The user's offline process curve presets.", Json{{"type", "array"}},
				Json::array()}},
			{}};
		const Json presetRulesSchema = objectSchema(
			{{"type", {{"type", "string"}, {"enum", {"fade", "envelope"}}}}, {"settings", {{"type", "object"}}}},
			{"type", "settings"});
		const auto presets = std::make_shared<RulePresets<ProcessPreset>>(
			RulePresetKind<ProcessPreset>{"clip.processPresets", &processPresetsFormat, "offline process preset",
				"clip.processPresetsChanged", &noProcessPresets, [](const Json& rules) { return rules; },
				[presetRulesSchema](const Json& rules)
				{
					const std::string problem = validate(rules, presetRulesSchema, "preset");
					if (!problem.empty())
						throw std::invalid_argument(problem);
					try
					{
						normalizedCurvePresetSettings(rules.at("type").get<std::string>(), rules.at("settings"));
					}
					catch (const std::exception& error)
					{
						throw std::invalid_argument(error.what());
					}
					return rules;
				},
				"preset", [](const ProcessPreset& preset)
				{ return preset.rules.at("type").get<std::string>() + "\n" + preset.name; }},
			engine.settingsDirectory());
		const Json preset = objectSchema({{"name", {{"type", "string"}}}, {"factory", {{"type", "boolean"}}},
											 {"type", {{"type", "string"}}}, {"settings", {{"type", "object"}}}},
			{"name", "factory", "type", "settings"});
		const auto listedPresets = [presets]()
		{
			Json listed = presets->toJson();
			for (Json& item : listed.at("presets"))
			{
				const Json rules = item.at("preset");
				item["type"] = rules.at("type");
				item["settings"] = rules.at("settings");
				item.erase("preset");
			}
			return listed;
		};
		engine.registerCommand(
			{"clip.processPresets", 1,
				"The user's presets of the offline processing panels' curves (reference manual pp. 589-590), kept "
				"in the settings folder, so they come back when Kuhbeat starts again. Each has its name, factory "
				"(false: they are all the user's), type (fade for Fade In and Fade Out, envelope for Envelope) and "
				"settings: a fade's shape, points and interpolation, or an envelope's points with positions from 0 "
				"to 1 across the section, and its interpolation. file is where they are kept (null if in memory "
				"only), readOnly whether changes are saved, and problems what was wrong with the file.",
				objectSchema({}, {}),
				objectSchema(
					{{"presets", {{"type", "array"}, {"items", preset}}}, {"file", {{"type", {"string", "null"}}}},
						{"readOnly", {{"type", "boolean"}}}, {"problems", {{"type", "array"}}}},
					{"presets", "file", "readOnly", "problems"}),
				true},
			[listedPresets](CommandContext&) { return listedPresets(); });
		engine.registerCommand(
			{"clip.saveProcessPreset", 1,
				"Saves the curve of an offline process panel's preset (reference manual pp. 589-590) as the preset "
				"named name of type type, replacing the one of that type and name. type is fade (settings: shape, "
				"points and interpolation, as a fadeIn process has them) or envelope (settings: points with positions "
				"from 0 to 1 across the section, volumes in dB and curve bends, and interpolation). Emits "
				"clip.processPresetsChanged with the presets' names. Returns the preset.",
				objectSchema(
					{{"name", {{"type", "string"}}}, {"type", {{"type", "string"}, {"enum", {"fade", "envelope"}}}},
						{"settings", {{"type", "object"}}}},
					{"name", "type", "settings"}),
				objectSchema({{"preset", preset}}, {"preset"}), false},
			[presets](CommandContext& context)
			{
				const Json& parameters = context.parameters();
				const std::string name = parameters.at("name").get<std::string>();
				const std::string type = parameters.at("type").get<std::string>();
				Json settings;
				try
				{
					settings = normalizedCurvePresetSettings(type, parameters.at("settings"));
				}
				catch (const std::exception& error)
				{
					throw CommandError(error.what());
				}
				presets->save(ProcessPreset{name, {{"type", type}, {"settings", settings}}});
				presets->announce(context);
				return Json{{"preset", {{"name", name}, {"factory", false}, {"type", type}, {"settings", settings}}}};
			});
		engine.registerCommand(
			{"clip.removeProcessPreset", 1,
				"Removes the offline process curve preset named name of type type (reference manual pp. 589-590), "
				"leaving a preset of the other type with that name. Emits clip.processPresetsChanged with the "
				"presets' names.",
				objectSchema(
					{{"name", {{"type", "string"}}}, {"type", {{"type", "string"}, {"enum", {"fade", "envelope"}}}}},
					{"name", "type"}),
				objectSchema({}), false},
			[presets](CommandContext& context)
			{
				const Json& parameters = context.parameters();
				presets->remove(ProcessPreset{parameters.at("name").get<std::string>(),
					{{"type", parameters.at("type").get<std::string>()}, {"settings", Json::object()}}});
				presets->announce(context);
				return Json::object();
			});
	}
}
