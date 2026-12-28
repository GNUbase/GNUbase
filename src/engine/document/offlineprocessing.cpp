// SPDX-License-Identifier: GPL-3.0-or-later
// Non-destructive offline processing (#141, reference manual pp. 575-598): a clip's stack of built-in processes. A job
// renders the stack from the clip's source file into a new float WAV file and clip.applyProcessing points the clip at
// it, as one undo step. The source file is never written, so removing the processes makes the clip play it again.
#include "engine/document/offlineprocessing.h"

#include "engine/analysis/analysis.h"
#include "engine/audio/fades.h"
#include "engine/audiofile/audiofile.h"
#include "engine/audiofile/resampler.h"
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

#include <algorithm>
#include <cmath>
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
				"envelope", "stereoFlip", "pitchShift", "resample", "timeStretch"};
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

		// The settings of a process with everything filled in, or CommandError if they don't fit the type, the audio's
		// channels or its length.
		Json normalizedSettings(const std::string& type, const Json& given, int channels, time::Samples length)
		{
			Json settings = given.is_null() ? Json::object() : given;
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
				allowOnly(settings, {"shape"}, type);
				const std::string shape = nameSetting(settings, "shape", "linear", fadeShapeNames());
				return {{"shape", shape}};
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
				allowOnly(settings, {"points"}, type);
				require(
					settings.contains("points") && settings.at("points").is_array() && !settings.at("points").empty(),
					"an envelope needs points: [{position, volume, curve}]");
				std::vector<Json> points;
				for (const Json& item : settings.at("points"))
				{
					allowOnly(item, {"position", "volume", "curve"}, "an envelope point");
					require(item.contains("position") && item.at("position").is_number() && item.at("position") >= 0 &&
							item.at("position") <= length,
						"a point's position must be a frame from 0 to " + std::to_string(length));
					points.push_back({{"position", frameJson(item.at("position").get<double>())},
						{"volume", numberSetting(item, "volume", 0.0, g_minEventVolume, 20.0)},
						{"curve", numberSetting(item, "curve", 0.0, -1.0, 1.0)}});
				}
				std::stable_sort(points.begin(), points.end(),
					[](const Json& a, const Json& b) { return a.at("position") < b.at("position"); });
				return {{"points", points}};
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
			allowOnly(settings, {}, type); // reverse, silence and dcOffset have none
			return Json::object();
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

		// How long the section of a process, frames long before it, is after it.
		time::Samples sectionLength(const OfflineProcess& process, time::Samples frames)
		{
			const Json settings = Json::parse(process.settings);
			time::Samples length = frames;
			if (const std::optional<double> factor = resampleFactor(process.type, settings))
				length = Resampler::outputLength(frames, 1.0, *factor);
			else if (process.type == "timeStretch")
				length = dsp::stretchedLength(frames, settings.at("ratio").get<double>() / 100.0);
			return std::max<time::Samples>(length, 1);
		}

		// Rendering

		struct Progress
		{
			time::Samples done = 0;
			time::Samples total = 1;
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
				m_job.progress(
					0.95 * static_cast<double>(m_progress.done) / static_cast<double>(m_progress.total), m_input.path);
			}

			MediaFile m_input;
			JobContext& m_job;
			Progress& m_progress;
			std::unique_ptr<AudioFileReader> m_reader;
			std::unique_ptr<AudioFileWriter> m_writer;
		};

		// Runs one process over its section of the input. Frames before and after it pass unchanged.
		void renderStage(
			Engine& engine, Stage& stage, OfflineProcess& process, const MediaFile& input, const OfflineFrames& before)
		{
			if (process.type == g_extensionProcess) // always the whole clip
			{
				Json settings = Json::parse(process.settings);
				const std::vector<uint8_t> edits = playExtension(engine, settings, input,
					[&stage](const float* frames, size_t count) { stage.append(frames, count); });
				settings["state"] = toBase64(edits);
				process.settings = settings.dump();
				stage.close();
				return;
			}
			const Json settings = Json::parse(process.settings);
			const std::string& type = process.type;
			const OfflineFrames::Change section = before.section(process);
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
				const FadeShape shape =
					fadeShapeFromName(settings.at("shape").get<std::string>()).value_or(FadeShape::Linear);
				if (type == "fadeIn")
					scale([&](time::Samples frame)
						{ return fadeGain(shape, static_cast<double>(frame - start) / frameCount); });
				else
					scale([&](time::Samples frame)
						{ return fadeGain(shape, 1.0 - (static_cast<double>(frame - start + 1) / frameCount)); });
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
					const double volume = point.at("volume").get<double>();
					points.push_back({std::llround(before.fromSource(point.at("position").get<double>())),
						volume <= g_minEventVolume ? 0.0 : dbToGain(volume), point.at("curve").get<double>()});
				}
				scale([&points](time::Samples frame) { return curveGain(points, static_cast<double>(frame)); });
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
			for (const Json& item : parameters.at("processes"))
			{
				stack.push_back(offlineProcessFromJson(item, 0));
				if (newVersion || stack.back().id == 0)
					stack.back().id = project.newId();
			}
			const ObjectId original = old.sourceMedia != 0 ? old.sourceMedia : old.media;
			const MediaFile source = project.media.at(original);
			const OfflineFrames before(old.processes, source.length);
			const OfflineFrames after(stack, source.length);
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
				const auto at = [&](double frame) { return after.fromSource(before.toSource(frame)); };
				const auto move = [&](time::Samples frame)
				{
					return frame >= oldLength
						? after.length
						: std::min<time::Samples>(std::llround(at(static_cast<double>(frame))), after.length);
				};
				const FrameMove moves{move, move, {}};
				id = replaceClipMedia(project, model, context, {old.id, event, played, &moves},
					[&](Clip& clip)
					{
						std::vector<double> breaks;
						for (const OfflineFrames* frames : {&before, &after})
							for (const double frame : frames->breaks())
								if (frame < static_cast<double>(source.length))
									breaks.push_back(before.fromSource(frame));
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

	MediaFile renderProcesses(Engine& engine, JobContext& job, const MediaFile& source,
		std::vector<OfflineProcess>& stack, const std::filesystem::path& folder, std::vector<std::string>& written)
	{
		OfflineFrames lengths({}, source.length);
		Progress progress{0, 0};
		for (const OfflineProcess& process : stack)
		{
			if (process.bypass)
				continue;
			lengths.add(process);
			progress.total += lengths.length;
		}
		progress.total = std::max<time::Samples>(progress.total, 1);
		job.progress(0.0, source.path);
		MediaFile current = source;
		OfflineFrames before({}, source.length);
		for (OfflineProcess& process : stack)
		{
			if (process.bypass)
				continue;
			job.checkCancelled();
			std::filesystem::create_directories(folder);
			MediaFile next = source;
			next.path = createFreeFile(folder, "Processed.wav").u8string();
			written.push_back(next.path);
			{
				Stage stage(current, next.path, job, progress);
				renderStage(engine, stage, process, current, before);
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

	Json renderClip(Engine& engine, JobContext& job, const MediaFile& source, std::vector<OfflineProcess> stack,
		const std::filesystem::path& folder, Json parameters)
	{
		std::vector<std::string> written;
		try
		{
			const MediaFile rendered = renderProcesses(engine, job, source, stack, folder, written);
			Json processes = Json::array();
			for (const OfflineProcess& process : stack)
				processes.push_back(toJson(process));
			parameters["processes"] = std::move(processes);
			if (!written.empty())
				parameters["rendered"] = {{"path", rendered.path}, {"sampleRate", rendered.sampleRate},
					{"channels", rendered.channels}, {"length", rendered.length}};
			return job.command("clip.applyProcessing", parameters);
		}
		catch (const AudioFileError& error)
		{
			removeFiles(written);
			throw CommandError(error.what());
		}
		catch (const std::invalid_argument& error)
		{
			removeFiles(written);
			throw CommandError(error.what());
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
		require(OfflineFrames(stack, source.length).length <= time::g_maxPosition,
			"the processed clip exceeds the maximum length");
		const bool render =
			std::any_of(stack.begin(), stack.end(), [](const OfflineProcess& process) { return !process.bypass; });
		std::filesystem::path folder;
		if (render)
		{
			folder = model.writeFolder();
			require(!folder.empty(), "there is no folder for the processed audio: save the project first");
		}
		Json parameters = {{"clip", clip.id}, {"revision", context.call("project.revision").at("revision")}};
		if (newVersion != 0)
			parameters["event"] = newVersion;
		return engine.startJob("clip.process",
			[&engine, source = std::move(source), stack = std::move(stack), folder = std::move(folder),
				parameters = std::move(parameters)](JobContext& job)
			{ return renderClip(engine, job, source, stack, folder, parameters); });
	}

	OfflineFrames::OfflineFrames(const std::vector<OfflineProcess>& processes, time::Samples sourceLength)
		: length(sourceLength)
	{
		for (const OfflineProcess& process : processes)
			if (!process.bypass)
				add(process);
	}

	void OfflineFrames::add(const OfflineProcess& process)
	{
		if (process.type == g_extensionProcess)
			return; // an extension renders the whole input at its existing length
		const Change change = section(process);
		if (change.length == change.end - change.start)
			return;
		changes.push_back(change);
		length += change.length - (change.end - change.start);
	}

	OfflineFrames::Change OfflineFrames::section(const OfflineProcess& process) const
	{
		const time::Samples start = std::clamp<time::Samples>(std::llround(fromSource(process.start)), 0, length - 1);
		const time::Samples end = std::clamp<time::Samples>(std::llround(fromSource(process.end)), start + 1, length);
		return {start, end, sectionLength(process, end - start)};
	}

	double OfflineFrames::fromSource(double frame) const
	{
		for (const Change& change : changes)
		{
			const auto start = static_cast<double>(change.start);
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
			slack = ((slack + 8.0) * std::max(1.0, change.ratio())) + 4.0;
		return std::abs(static_cast<double>(length - renderedLength)) <= slack;
	}

	bool isOfflineProcessType(const std::string& type)
	{
		const std::vector<std::string> types = processTypes();
		return type == g_extensionProcess || std::find(types.begin(), types.end(), type) != types.end();
	}

	std::string normalizedOfflineSettings(
		const std::string& type, const std::string& settings, int channels, time::Samples length)
	{
		if (type == g_extensionProcess)
			return normalizedExtensionSettings(Json::parse(settings)).dump();
		return normalizedSettings(type, Json::parse(settings), channels, length).dump();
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
			"name, linear}; invertPhase {channels: all, left or right}; envelope {points: [{position: clip frame, "
			"volume: dB, curve: -1 to 1}], the clip's gain along them}; stereoFlip {mode: flipLeftRight, "
			"leftToStereo, rightToStereo, merge (the mean) or subtract (half of right minus left)}; pitchShift "
			"{semitones, cents, timeCorrection: true keeps the length, false changes it with the pitch as another "
			"playback speed does, preset: a stretch preset name, formants: keeps the spectral envelope, window, "
			"smear and formantShift: as in media.stretch; all from preset on count with time correction}; resample "
			"{difference: how much higher the new sample rate is, in percent of "
			"the file's, -90 to 900: a higher one plays longer and lower}; timeStretch {ratio: the new length in "
			"percent, 10 to 1000, 100; preset}. ";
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
			"their "
			"quantize origins. A process in the project has its start, end and envelope points in frames of the source "
			"file, fractions of one inside stretched audio, so it stays on its audio whatever the others do; clipStart "
			"and clipEnd are where its section is in the clip as it plays now, inputLength and outputLength how many "
			"frames long it is in the audio the process gets and after the process. A change of the project while the "
			"job runs makes it fail. Emits media.added and clip.changed, or for a new version clip.added and "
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
				"Adds a built-in audio process to a clip's offline processing (reference "
				"manual pp. 575-598) at index (default: the end of the stack, whose processes run in order on the "
				"clip's original audio). type: " +
					Json(processTypes()).dump() + "; " + settingsText +
					"start and end, in frames of the clip as it plays now, are the section it works on "
					"(default: the whole clip); so are an envelope's points. " +
					jobText,
				objectSchema({{"clip", integer}, {"event", integer}, {"sharedCopies", sharedCopies},
								 {"type", {{"type", "string"}, {"enum", processTypes()}}}, {"settings", processJson},
								 {"start", integer}, {"end", integer}, {"index", integer}},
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
				const auto start = parameters.value("start", time::Samples{0});
				const auto end = parameters.value("end", media.length);
				require(start >= 0 && start < end && end <= media.length,
					"start and end must be within the clip (0 to " + std::to_string(media.length) +
						"), start before end");
				const time::Samples sourceLength =
					project.media.at(clip.sourceMedia != 0 ? clip.sourceMedia : clip.media).length;
				const OfflineFrames frames(clip.processes, sourceLength);
				const auto toSource = [&](double frame)
				{
					const auto whole = static_cast<double>(sourceLength);
					return frame >= static_cast<double>(media.length) ? whole : std::min(frames.toSource(frame), whole);
				};
				process.start = toSource(static_cast<double>(start));
				process.end = toSource(static_cast<double>(end));
				Json settings = normalizedSettings(
					process.type, parameters.value("settings", Json::object()), media.channels, media.length);
				if (process.type == "envelope")
					for (Json& point : settings.at("points"))
						point["position"] = frameJson(toSource(point.at("position").get<double>()));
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
				process.start = parameters.value("start", process.start);
				process.end = parameters.value("end", process.end);
				require(process.start >= 0.0 && process.start < process.end &&
						process.end <= static_cast<double>(media.length),
					"start and end must be within the source file (0 to " + std::to_string(media.length) +
						"), start before end");
				process.settings = normalizedSettings(process.type,
					parameters.contains("settings") ? parameters.at("settings") : Json::parse(process.settings),
					media.channels, media.length)
									   .dump();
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
	}
}
