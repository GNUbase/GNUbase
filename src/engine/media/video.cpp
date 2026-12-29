// SPDX-License-Identifier: GPL-3.0-or-later
#include "engine/media/video.h"

#include "engine/engine.h"
#include "engine/settings/store.h"
#include "engine/settings/usersettings.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <memory>
#include <set>
#include <stdexcept>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

namespace gnubase::engine
{
	namespace
	{
		constexpr double g_maxOffsetMs = 10000.0;
		constexpr int g_maxOutputSize = 16384;

		std::string oneOf(const std::string& value, std::initializer_list<const char*> names, const char* what)
		{
			for (const char* name : names)
				if (value == name)
					return value;
			std::string allowed;
			for (const char* name : names)
				allowed += (allowed.empty() ? "" : ", ") + std::string("\"") + name + "\"";
			throw std::invalid_argument(std::string(what) + " must be one of " + allowed + ", not \"" + value + "\"");
		}

		Json enumSchema(std::initializer_list<const char*> names)
		{
			Json values = Json::array();
			for (const char* name : names)
				values.push_back(name);
			return {{"type", "string"}, {"enum", std::move(values)}};
		}

		Json objectSchema(Json properties)
		{
			return {{"type", "object"}, {"properties", std::move(properties)}, {"additionalProperties", false}};
		}

		void requireOffsetMs(double offsetMs)
		{
			if (offsetMs < -g_maxOffsetMs || offsetMs > g_maxOffsetMs)
				throw std::invalid_argument("offsetMs must be -10000 to 10000 ms");
		}

		Json outputJson(const VideoOutput& output)
		{
			return {{"id", output.id}, {"display", output.display}, {"width", output.width}, {"height", output.height},
				{"fullscreen", output.fullscreen}, {"offsetMs", output.offsetMs}};
		}

		void validateOutput(const VideoOutput& output)
		{
			if (output.id == 0)
				throw std::invalid_argument("a video output needs a positive id");
			if (output.display.empty())
				throw std::invalid_argument("display must name a connected monitor");
			if (output.width < 1 || output.width > g_maxOutputSize)
				throw std::invalid_argument("width must be 1 to 16384 pixels");
			if (output.height < 1 || output.height > g_maxOutputSize)
				throw std::invalid_argument("height must be 1 to 16384 pixels");
			requireOffsetMs(output.offsetMs);
		}

		VideoOutput videoOutputFromJson(const Json& json)
		{
			if (!json.is_object() || !json.contains("id"))
				throw std::invalid_argument("a video output needs an id");
			VideoOutput output;
			output.id = json.at("id").get<uint64_t>();
			output.display = json.value("display", std::string());
			output.width = json.value("width", 0);
			output.height = json.value("height", 0);
			output.fullscreen = json.value("fullscreen", false);
			output.offsetMs = json.value("offsetMs", 0.0);
			validateOutput(output);
			return output;
		}

		Json outputSchema()
		{
			Json schema = objectSchema(
				{{"id", {{"type", "integer"}, {"minimum", 1}}}, {"display", {{"type", "string"}, {"minLength", 1}}},
					{"width", {{"type", "integer"}, {"minimum", 1}, {"maximum", g_maxOutputSize}}},
					{"height", {{"type", "integer"}, {"minimum", 1}, {"maximum", g_maxOutputSize}}},
					{"fullscreen", {{"type", "boolean"}}},
					{"offsetMs", {{"type", "number"}, {"minimum", -g_maxOffsetMs}, {"maximum", g_maxOffsetMs}}}});
			schema["required"] = Json::array({"id", "display", "width", "height", "fullscreen", "offsetMs"});
			return schema;
		}

		Json outputFields()
		{
			return {{"display", {{"type", "string"}, {"minLength", 1}}},
				{"width", {{"type", "integer"}, {"minimum", 1}, {"maximum", g_maxOutputSize}}},
				{"height", {{"type", "integer"}, {"minimum", 1}, {"maximum", g_maxOutputSize}}},
				{"fullscreen", {{"type", "boolean"}}},
				{"offsetMs", {{"type", "number"}, {"minimum", -g_maxOffsetMs}, {"maximum", g_maxOffsetMs}}}};
		}
	}

	Json toJson(const VideoStream& video)
	{
		return {{"width", video.width}, {"height", video.height}, {"frames", video.frames},
			{"framesPerSecond", video.framesPerSecond}, {"variableFrameRate", video.variableFrameRate}};
	}

	VideoStream videoStreamFromJson(const Json& json)
	{
		VideoStream video;
		video.width = json.at("width").get<int>();
		video.height = json.at("height").get<int>();
		video.frames = json.at("frames").get<int64_t>();
		video.framesPerSecond = json.at("framesPerSecond").get<double>();
		video.variableFrameRate = json.value("variableFrameRate", false);
		if (video.width <= 0 || video.height <= 0 || video.frames <= 0 || video.framesPerSecond <= 0.0)
			throw std::invalid_argument("not a video stream: " + json.dump());
		return video;
	}

	bool operator==(const VideoSettings& a, const VideoSettings& b)
	{
		return std::tie(a.outputDevice, a.offsetMs, a.colorSpace, a.filesColorSpace, a.showTimecode, a.timecodePosition,
				   a.playerSize, a.playerAspect, a.outputs) ==
			std::tie(b.outputDevice, b.offsetMs, b.colorSpace, b.filesColorSpace, b.showTimecode, b.timecodePosition,
				b.playerSize, b.playerAspect, b.outputs);
	}

	Json toJson(const VideoSettings& settings)
	{
		Json outputs = Json::array();
		for (const VideoOutput& output : settings.outputs)
			outputs.push_back(outputJson(output));
		return {{"outputDevice", settings.outputDevice}, {"offsetMs", settings.offsetMs},
			{"colorSpace", settings.colorSpace}, {"filesColorSpace", settings.filesColorSpace},
			{"showTimecode", settings.showTimecode}, {"timecodePosition", settings.timecodePosition},
			{"playerSize", settings.playerSize}, {"playerAspect", settings.playerAspect},
			{"outputs", std::move(outputs)}};
	}

	VideoSettings videoSettingsFromJson(const Json& json)
	{
		VideoSettings settings;
		settings.outputDevice = oneOf(json.value("outputDevice", settings.outputDevice), {"onscreen"}, "outputDevice");
		settings.offsetMs = json.value("offsetMs", settings.offsetMs);
		requireOffsetMs(settings.offsetMs);
		settings.colorSpace =
			oneOf(json.value("colorSpace", settings.colorSpace), {"auto", "srgb", "p3d65", "none"}, "colorSpace");
		settings.filesColorSpace = oneOf(json.value("filesColorSpace", settings.filesColorSpace),
			{"auto", "srgb", "p3d65", "none"}, "filesColorSpace");
		settings.showTimecode = json.value("showTimecode", settings.showTimecode);
		settings.timecodePosition = oneOf(json.value("timecodePosition", settings.timecodePosition),
			{"topLeft", "topRight", "bottomLeft", "bottomRight"}, "timecodePosition");
		settings.playerSize = oneOf(json.value("playerSize", settings.playerSize),
			{"quarter", "half", "actual", "double", "fullscreen"}, "playerSize");
		settings.playerAspect =
			oneOf(json.value("playerAspect", settings.playerAspect), {"none", "internal", "external"}, "playerAspect");
		if (const auto found = json.find("outputs"); found != json.end())
		{
			if (!found->is_array())
				throw std::invalid_argument("outputs must be an array");
			std::set<uint64_t> ids;
			for (const Json& item : *found)
			{
				VideoOutput output = videoOutputFromJson(item);
				if (!ids.insert(output.id).second)
					throw std::invalid_argument("video output id " + std::to_string(output.id) + " is used twice");
				settings.outputs.push_back(std::move(output));
			}
		}
		return settings;
	}

	Json videoSettingsSchema()
	{
		const Json booleanSchema = {{"type", "boolean"}};
		return objectSchema({{"outputDevice", enumSchema({"onscreen"})},
			{"offsetMs", {{"type", "number"}, {"minimum", -g_maxOffsetMs}, {"maximum", g_maxOffsetMs}}},
			{"colorSpace", enumSchema({"auto", "srgb", "p3d65", "none"})},
			{"filesColorSpace", enumSchema({"auto", "srgb", "p3d65", "none"})}, {"showTimecode", booleanSchema},
			{"timecodePosition", enumSchema({"topLeft", "topRight", "bottomLeft", "bottomRight"})},
			{"playerSize", enumSchema({"quarter", "half", "actual", "double", "fullscreen"})},
			{"playerAspect", enumSchema({"none", "internal", "external"})},
			{"outputs", {{"type", "array"}, {"items", outputSchema()}}}});
	}

	void registerVideoSettingCommands(Engine& engine, settings::Store& store)
	{
		const Json settingsSchema = videoSettingsSchema();
		// The connected monitors, as the UI shell reports them (#1874): not a user setting, since monitors come and
		// go at runtime.
		const auto displays = std::make_shared<std::vector<std::string>>();

		engine.registerCommand(
			{"video.get", 1,
				"The video output and player settings (reference manual pp. 1531-1533): the active output device, the "
				"video offset in milliseconds, the color spaces of the output device and of the project's video files, "
				"whether the video player window shows the timecode and where, the window's size and aspect ratio "
				"mode, and outputs: the video outputs on several displays (#1874), each with its display, windowed "
				"size, full screen setting and offset. They are user settings (video.settings), the same in every "
				"project.",
				CommandInfo{}.parameters, settingsSchema, true},
			[&store](CommandContext&) { return toJson(videoSettingsFromJson(store.value("video.settings"))); });

		engine.registerCommand(
			{"video.set", 1,
				"Changes the video output and player settings (reference manual pp. 1531-1533); what isn't given "
				"stays. Saves the settings file. Emits video.changed and settings.changed with the new values, "
				"unless they had them already.",
				settingsSchema, settingsSchema, false},
			[&store](CommandContext& context)
			{
				const Json& parameters = context.parameters();
				Json merged = store.value("video.settings");
				for (const auto& entry : parameters.items())
					merged[entry.key()] = entry.value();
				const VideoSettings changed = videoSettingsFromJson(merged);
				const VideoSettings before = videoSettingsFromJson(store.value("video.settings"));
				const Json value = toJson(changed);
				if (changed == before)
				{
					context.markUnchanged();
					return value;
				}
				store.set("video.settings", value);
				context.emit("video.changed", {{"settings", value}});
				context.emit("settings.changed", {{"values", {{"video.settings", value}}}});
				return value;
			});

		Json addParameters = objectSchema(outputFields());
		addParameters["required"] = Json::array({"display", "width", "height"});
		engine.registerCommand(
			{"video.output.add", 1,
				"Adds a video output on a display (#1874): display names the connected monitor, width and height give "
				"its windowed size in pixels, fullscreen says whether it fills the monitor, and offsetMs how much "
				"earlier its picture is delivered to make up for the display's delay (reference manual p. 1532). An "
				"output whose display is gone falls back to the video player window (CLAUDE.md, rule 10). Saves the "
				"settings file and emits video.changed and settings.changed with the new settings.",
				addParameters, objectSchema({{"output", outputSchema()}}), false},
			[&store](CommandContext& context) -> Json
			{
				const VideoSettings before = videoSettingsFromJson(store.value("video.settings"));
				const Json& parameters = context.parameters();
				VideoOutput output;
				output.id = 1;
				for (const VideoOutput& existing : before.outputs)
					output.id = std::max(output.id, existing.id + 1);
				output.display = parameters.at("display").get<std::string>();
				output.width = parameters.at("width").get<int>();
				output.height = parameters.at("height").get<int>();
				output.fullscreen = parameters.value("fullscreen", false);
				output.offsetMs = parameters.value("offsetMs", 0.0);
				validateOutput(output);
				VideoSettings changed = before;
				changed.outputs.push_back(output);
				const Json value = toJson(changed);
				store.set("video.settings", value);
				context.emit("video.changed", {{"settings", value}});
				context.emit("settings.changed", {{"values", {{"video.settings", value}}}});
				return {{"output", outputJson(output)}};
			});

		Json setProperties = outputFields();
		setProperties["output"] = {{"type", "integer"}, {"minimum", 1}};
		Json setParameters = objectSchema(setProperties);
		setParameters["required"] = Json::array({"output"});
		engine.registerCommand(
			{"video.output.set", 1,
				"Changes one video output (#1874), by its id: display, width, height, fullscreen and offsetMs, as "
				"video.output.add takes them; what isn't given stays. Refuses an id that no output has. Saves the "
				"settings file and emits video.changed and settings.changed when anything changed.",
				setParameters, objectSchema({{"output", outputSchema()}}), false},
			[&store](CommandContext& context) -> Json
			{
				const VideoSettings before = videoSettingsFromJson(store.value("video.settings"));
				const Json& parameters = context.parameters();
				const uint64_t id = parameters.at("output").get<uint64_t>();
				VideoSettings changed = before;
				const auto found = std::find_if(changed.outputs.begin(), changed.outputs.end(),
					[&id](const VideoOutput& output) { return output.id == id; });
				if (found == changed.outputs.end())
					throw CommandError("no video output " + std::to_string(id));
				if (parameters.contains("display"))
					found->display = parameters.at("display").get<std::string>();
				if (parameters.contains("width"))
					found->width = parameters.at("width").get<int>();
				if (parameters.contains("height"))
					found->height = parameters.at("height").get<int>();
				if (parameters.contains("fullscreen"))
					found->fullscreen = parameters.at("fullscreen").get<bool>();
				if (parameters.contains("offsetMs"))
					found->offsetMs = parameters.at("offsetMs").get<double>();
				validateOutput(*found);
				const Json output = outputJson(*found);
				if (changed == before)
				{
					context.markUnchanged();
					return {{"output", output}};
				}
				const Json value = toJson(changed);
				store.set("video.settings", value);
				context.emit("video.changed", {{"settings", value}});
				context.emit("settings.changed", {{"values", {{"video.settings", value}}}});
				return {{"output", output}};
			});

		engine.registerCommand(
			{"video.output.remove", 1,
				"Removes a video output (#1874), by its id. Refuses an id that no output has. Saves the settings file "
				"and emits video.changed and settings.changed.",
				objectSchema({{"output", {{"type", "integer"}, {"minimum", 1}}}}), Json::object(), false},
			[&store](CommandContext& context) -> Json
			{
				const VideoSettings before = videoSettingsFromJson(store.value("video.settings"));
				const uint64_t id = context.parameters().at("output").get<uint64_t>();
				VideoSettings changed = before;
				const auto found = std::find_if(changed.outputs.begin(), changed.outputs.end(),
					[&id](const VideoOutput& output) { return output.id == id; });
				if (found == changed.outputs.end())
					throw CommandError("no video output " + std::to_string(id));
				changed.outputs.erase(found);
				const Json value = toJson(changed);
				store.set("video.settings", value);
				context.emit("video.changed", {{"settings", value}});
				context.emit("settings.changed", {{"values", {{"video.settings", value}}}});
				return Json::object();
			});

		Json shownSchema = objectSchema(
			{{"id", {{"type", "integer"}, {"minimum", 1}}}, {"display", {{"type", "string"}, {"minLength", 1}}},
				{"width", {{"type", "integer"}, {"minimum", 1}, {"maximum", g_maxOutputSize}}},
				{"height", {{"type", "integer"}, {"minimum", 1}, {"maximum", g_maxOutputSize}}},
				{"fullscreen", {{"type", "boolean"}}},
				{"offsetMs", {{"type", "number"}, {"minimum", -g_maxOffsetMs}, {"maximum", g_maxOffsetMs}}},
				{"connected", {{"type", "boolean"}}}, {"fallback", {{"type", "boolean"}}},
				{"frame", {{"type", {"integer", "null"}}}}, {"timecode", {{"type", {"string", "null"}}}}});
		shownSchema["required"] = Json::array({"id", "display", "width", "height", "fullscreen", "offsetMs",
			"connected", "fallback", "frame", "timecode"});
		Json listResult = objectSchema({{"outputs", {{"type", "array"}, {"items", shownSchema}}}});
		listResult["required"] = Json::array({"outputs"});
		engine.registerCommand(
			{"video.output.list", 1,
				"The video outputs on displays (#1874) in the order they were added, each with its settings, whether "
				"its display is connected, fallback: whether the output therefore shows in the video player window "
				"(CLAUDE.md, rule 10), and the frame and timecode it shows at the project position (position in "
				"samples, default: the cursor). Each output shows the video at that position plus its own offsetMs, "
				"which makes up for its display's delay; frame and timecode are null when no video plays there.",
				objectSchema({{"position", {{"type", "integer"}, {"minimum", 0}}}}), listResult, true},
			[&store, displays](CommandContext& context) -> Json
			{
				const VideoSettings settings = videoSettingsFromJson(store.value("video.settings"));
				Json outputs = Json::array();
				if (settings.outputs.empty())
					return {{"outputs", std::move(outputs)}};
				const double sampleRate = context.call("project.get").at("sampleRate").get<double>();
				const int64_t base = context.parameters().contains("position")
					? context.parameters().at("position").get<int64_t>()
					: context.call("transport.get").at("position").get<int64_t>();
				for (const VideoOutput& output : settings.outputs)
				{
					const int64_t offset = static_cast<int64_t>(std::llround(output.offsetMs * sampleRate / 1000.0));
					const Json frame =
						context.call("video.frameAt", {{"position", std::max<int64_t>(0, base + offset)}});
					const bool connected =
						std::find(displays->begin(), displays->end(), output.display) != displays->end();
					outputs.push_back({{"id", output.id}, {"display", output.display}, {"width", output.width},
						{"height", output.height}, {"fullscreen", output.fullscreen}, {"offsetMs", output.offsetMs},
						{"connected", connected}, {"fallback", !connected}, {"frame", frame.at("frame")},
						{"timecode", frame.at("timecode")}});
				}
				return {{"outputs", std::move(outputs)}};
			});

		const Json displaySchema = {{"type", "string"}, {"minLength", 1}};
		engine.registerCommand(
			{"video.setDisplays", 1,
				"Sets the names of the connected monitors, primary first, as the UI shell reports them (#1874), so "
				"that video.output.list tells which outputs are on their display and which fall back to the video "
				"player window (CLAUDE.md, rule 10). Not a user setting: monitors connect and disconnect at runtime. "
				"Emits video.displaysChanged when the names change; an output whose display is gone goes on without "
				"an error.",
				objectSchema({{"displays", {{"type", "array"}, {"items", displaySchema}}}}),
				objectSchema({{"displays", {{"type", "array"}, {"items", displaySchema}}}}), false},
			[displays](CommandContext& context) -> Json
			{
				std::vector<std::string> names;
				for (const Json& item : context.parameters().at("displays"))
				{
					const std::string name = item.get<std::string>();
					if (!name.empty() && std::find(names.begin(), names.end(), name) == names.end())
						names.push_back(name);
				}
				Json result = Json::array();
				for (const std::string& name : names)
					result.push_back(name);
				if (names == *displays)
				{
					context.markUnchanged();
					return {{"displays", std::move(result)}};
				}
				*displays = std::move(names);
				context.emit("video.displaysChanged", {{"displays", result}});
				return {{"displays", std::move(result)}};
			});
	}
}
