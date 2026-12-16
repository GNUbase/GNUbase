// SPDX-License-Identifier: GPL-3.0-or-later
#include "engine/metronome/metronomecommands.h"

#include "engine/audio/audioengine.h"
#include "engine/document/projectmodel.h"
#include "engine/metronome/metronome.h"
#include "engine/metronome/metronomesettings.h"
#include "engine/metronome/patternlibrary.h"
#include "engine/rulepresets.h"

#include <algorithm>
#include <cstdint>
#include <exception>
#include <memory>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace gnubase::engine::metronome
{
	namespace
	{
		void require(bool condition, const std::string& message)
		{
			if (!condition)
				throw CommandError(message);
		}

		// What a change refers to must be there: output busses, an instrument channel and readable sample files.
		// References the change leaves as they were may be gone, removed since; they play nothing.
		void check(const Project& project, const MetronomeSettings& settings, const MetronomeSettings& before)
		{
			for (const ObjectId id : settings.outputs)
			{
				if (std::find(before.outputs.begin(), before.outputs.end(), id) != before.outputs.end())
					continue;
				bool found = false;
				for (const Bus& bus : project.busses)
					found = found || (bus.id == id && bus.direction == BusDirection::Output);
				require(found, "no output bus " + std::to_string(id));
			}
			if (settings.destination != 0 && settings.destination != before.destination)
			{
				const auto channel = project.channels.find(settings.destination);
				require(channel != project.channels.end() &&
						project.trackById.at(channel->second.track).type == TrackType::Instrument,
					"the MIDI click's destination " + std::to_string(settings.destination) +
						" is not an instrument channel");
			}
			for (size_t accent = 0; accent < settings.samples.size(); ++accent)
			{
				const std::string& path = settings.samples[accent].path;
				if (path.empty() || path == before.samples[accent].path)
					continue;
				try
				{
					SoundLibrary::check(path);
				}
				catch (const std::exception& error)
				{
					throw CommandError(
						"can't read the sample of accent " + std::to_string(accent + 1) + ": " + error.what());
				}
			}
		}

		Json changed(const Project& project, CommandContext& context)
		{
			Json result = toJson(project.metronome);
			context.emit("metronome.changed", result);
			return result;
		}

		Json soundSchema()
		{
			Json schema = settingsSchema().at("properties").at("audio");
			schema["properties"].erase("enabled");
			schema["properties"].erase("outputs");
			return schema;
		}

		Json soundSettings(const Json& json)
		{
			const std::string problem = validate(json, soundSchema(), "settings");
			if (!problem.empty())
				throw std::invalid_argument(problem);
			MetronomeSettings settings;
			try
			{
				apply(settings, {{"audio", json}}, true);
			}
			catch (const CommandError& error)
			{
				throw std::invalid_argument(error.what());
			}
			Json result = toJson(settings).at("audio");
			result.erase("enabled");
			result.erase("outputs");
			return result;
		}

		struct SoundPreset
		{
			std::string name;
			Json rules;
		};

		void registerSoundPresets(Engine& engine)
		{
			static const settings::Format format{"metronome-sound-presets", 1,
				{{"metronome.soundPresets", "The user's click sound presets.", {{"type", "array"}}, Json::array()}},
				{}};
			static const std::vector<SoundPreset> factory{{"Default Sounds", soundSettings(Json::object())}};
			const auto presets = std::make_shared<RulePresets<SoundPreset>>(
				RulePresetKind<SoundPreset>{"metronome.soundPresets", &format, "click sound preset",
					"metronome.soundPresetsChanged", &factory, [](const Json& settings) { return settings; },
					&soundSettings, "settings"},
				engine.settingsDirectory());
			const auto object = [](Json properties, Json required = Json::array())
			{
				return Json{{"type", "object"}, {"additionalProperties", false}, {"properties", std::move(properties)},
					{"required", std::move(required)}};
			};
			const Json name = {{"type", "string"}, {"minLength", 1}};
			Json sounds = soundSchema();
			sounds["required"] = {"sounds", "level", "beeps", "samples"};
			const Json presetSchema = object({{"name", name}, {"factory", {{"type", "boolean"}}}, {"settings", sounds}},
				{"name", "factory", "settings"});
			engine.registerCommand(
				{"metronome.soundPresets", 1,
					"Lists click sound presets: protected factory Default Sounds and the user's presets. Each has "
					"name, "
					"factory and settings: audio sounds, level, four beeps (frequency/level) and samples (path/level). "
					"No activation, routing, MIDI, count-in or patterns. Apply with metronome.set audio, or audition a "
					"draft. file is the library in the settings folder (null in memory), readOnly means changes aren't "
					"saved, problems reports unreadable entries retained in the file. Sample paths are references.",
					object(Json::object()),
					object({{"presets", {{"type", "array"}, {"items", presetSchema}}},
							   {"file", {{"type", {"string", "null"}}}}, {"readOnly", {{"type", "boolean"}}},
							   {"problems", {{"type", "array"}, {"items", {{"type", "string"}}}}}},
						{"presets", "file", "readOnly", "problems"}),
					true},
				[presets](CommandContext&) { return presets->toJson(); });
			engine.registerCommand(
				{"metronome.saveSoundPreset", 1,
					"Saves the sound fields of metronome.set audio as name, replacing the user's preset of that name: "
					"sounds (beeps/samples), level (dB, -144 to 6), four beeps (frequency 20-20000 Hz and level) and "
					"samples (path or null, level). No enabled or outputs. Omitted sound fields use defaults. Checks "
					"values and readable nonempty sample paths; stores references, not audio files. "
					"Factory presets are protected. Changes the library immediately, never the project or transport. "
					"Emits metronome.soundPresetsChanged with user preset names.",
					object({{"name", name}, {"settings", soundSchema()}}, {"name", "settings"}),
					object({{"preset", presetSchema}}, {"preset"}), false},
				[presets](CommandContext& context)
				{
					const SoundPreset preset{context.parameters().at("name").get<std::string>(),
						soundSettings(context.parameters().at("settings"))};
					for (const Json& sample : preset.rules.at("samples"))
						if (!sample.at("path").is_null())
							SoundLibrary::check(sample.at("path").get<std::string>());
					presets->save(preset);
					presets->announce(context);
					return Json{{"preset", presets->presetJson(preset, false)}};
				});
			engine.registerCommand(
				{"metronome.removeSoundPreset", 1,
					"Deletes a user click sound preset by name, including unreadable entries of that name. Factory "
					"presets are protected. Leaves project settings, transport and audition unchanged. Emits "
					"metronome.soundPresetsChanged with user preset names.",
					object({{"name", name}}, {"name"}), object(Json::object()), false},
				[presets](CommandContext& context)
				{
					presets->remove(context.parameters().at("name").get<std::string>());
					presets->announce(context);
					return Json::object();
				});
		}
	}

	void registerClickAuditionCommands(ProjectModel& model, Engine& engine, AudioEngine& audio)
	{
		const Json status = {{"type", "object"}, {"properties", {{"enabled", {{"type", "boolean"}}}}},
			{"required", {"enabled"}}, {"additionalProperties", false}};
		engine.registerCommand({"metronome.auditionStatus", 1, "Whether a draft metronome click is being auditioned.",
								   Json{{"type", "object"}, {"additionalProperties", false}}, status, true},
			[&audio](CommandContext&) { return Json{{"enabled", audio.clickAuditioning()}}; });
		engine.registerCommand(
			{"metronome.audition", 1,
				"Starts or updates audition of optional draft settings (as metronome.set), or stops it with enabled "
				"false. Omitted settings use the project's. Replaces the normal audio and MIDI click without editing "
				"the project or transport, independently of the click switch, playback and count-in options. Starts "
				"on beat one at the cursor's tempo and signature, kept until Stop; updates keep the beat clock. Stop "
				"restores the project's click. Project replacement or closing/resetting the device ends audition. "
				"Emits metronome.auditionChanged {enabled}.",
				Json{{"type", "object"}, {"additionalProperties", false},
					{"properties", {{"enabled", {{"type", "boolean"}}}, {"settings", settingsSchema()}}},
					{"required", {"enabled"}}},
				status, false},
			[&model, &audio](CommandContext& context)
			{
				if (context.parameters().at("enabled").get<bool>())
				{
					const Project& project = model.project();
					MetronomeSettings settings = project.metronome;
					if (const auto draft = context.parameters().find("settings"); draft != context.parameters().end())
						apply(settings, *draft, true);
					check(project, settings, project.metronome);
					audio.auditionClick(std::move(settings));
				}
				else
				{
					audio.auditionClick(std::nullopt);
				}
				return Json{{"enabled", audio.clickAuditioning()}};
			});
	}

	void registerMetronomeCommands(ProjectModel& model, Engine& engine)
	{
		registerSoundPresets(engine);
		registerPatternLibrary(engine);
		const Json integer = {{"type", "integer"}};
		// What metronome.set takes, all of it: the API references list the fields of audio, midi and countIn.
		Json settingsResult = settingsSchema();
		settingsResult["required"] = {"whilePlaying", "whileRecording", "audio", "midi", "countIn", "patterns"};

		engine.registerCommand(
			{"metronome.get", 1, "The project's metronome settings and click patterns (see metronome.set).",
				Json{{"type", "object"}, {"additionalProperties", false}}, settingsResult, true},
			[&model](CommandContext&) { return toJson(model.project().metronome); });
		model.addEdit(engine,
			{"metronome.set", 1,
				"Changes the given metronome settings and keeps the rest. The metronome switch, transport.set "
				"metronome, turns the click on; whilePlaying, whileRecording: when it sounds then. audio: the audio "
				"click; enabled, "
				"outputs (the output busses it plays through; empty: the main mix), level (dB, -144 to 6, on "
				"top of each accent's), sounds (beeps, or samples: sample files where an accent has one) and per "
				"accent "
				"1 to 4 by index, beeps [{frequency (Hz, 20-20000), level}] and samples [{path (an audio file, up to "
				"10 s are played, or null), level}]. midi: the MIDI click; enabled, destination (an instrument "
				"channel, or 0 or null for none) or port (a MIDI output port's key, backend/out/id as channel.set "
				"midiPort takes "
				"it, empty for none; the two replace each other, and a call that gives both is refused), channel "
				"(1-16) and per accent notes [{note (0-127), velocity (0-1)}]. countIn: "
				"enabled (transport.record from stop counts in first, whether the click is on or not), bars (1-16) "
				"and signature: start (the signature and tempo where recording starts), project (the bars before "
				"where playback starts, as the project has them) or custom (customSignature {numerator, "
				"denominator} at the tempo where recording starts). patterns replaces every click pattern (see "
				"metronome.setPattern). Accent 1 is the sound of a "
				"bar's first beat. Settings are not undo steps; they are saved with the project. The settings the "
				"project has already change nothing: no event, and the project doesn't count as modified.",
				settingsSchema(), settingsResult, false},
			"Change metronome settings",
			[](Project& project, CommandContext& context)
			{
				MetronomeSettings settings = project.metronome;
				apply(settings, context.parameters(), true);
				check(project, settings, project.metronome);
				if (settings == project.metronome)
				{
					context.markUnchanged(); // no change, so no modified project without an undo step
					return toJson(settings);
				}
				project.metronome = std::move(settings);
				return changed(project, context);
			});
		model.addEdit(engine,
			{"metronome.setPattern", 1,
				"Sets the click pattern of a time signature: accents, the bar's clicks, evenly spread over it, each "
				"with an accent from 1 (the first beat's sound) to 4, or 0 for a click that stays silent; up to 64 "
				"clicks, e.g. [1, 3, 3, 2, 3, 3] for triplet eighths in 2/4. Without accents, or with an empty array, "
				"the signature goes back to its default pattern: a click per beat, the first with accent 1, the others "
				"with accent 2. The patterns apply wherever a signature holds, during playback and count-ins. "
				"Signatures with a numerator up to 64 have patterns; longer bars click on every beat. The pattern "
				"the project has already changes nothing: no event, and the project doesn't count as modified.",
				Json{{"type", "object"}, {"additionalProperties", false},
					{"properties",
						{{"numerator", integer}, {"denominator", integer},
							{"accents", {{"type", "array"}, {"items", integer}}}}},
					{"required", {"numerator", "denominator"}}},
				settingsResult, false},
			"Change metronome settings",
			[](Project& project, CommandContext& context)
			{
				const Json& parameters = context.parameters();
				const auto numerator = parameters.at("numerator").get<int64_t>();
				const auto denominator = parameters.at("denominator").get<int64_t>();
				require(numerator >= 1 && numerator <= g_maxClicks && denominator >= 1 && denominator <= 16 &&
						(denominator & (denominator - 1)) == 0,
					"a time signature has a numerator from 1 to " + std::to_string(g_maxClicks) +
						" and a denominator of 1, 2, 4, 8 or 16");
				const time::TimeSignature signature{static_cast<int>(numerator), static_cast<int>(denominator)};
				MetronomeSettings settings = project.metronome;
				setPattern(settings, signature, parameters.value("accents", Json::array()));
				if (settings == project.metronome)
				{
					context.markUnchanged(); // no change, so no modified project without an undo step
					return toJson(settings);
				}
				project.metronome = std::move(settings);
				return changed(project, context);
			});
	}
}
