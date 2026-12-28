// SPDX-License-Identifier: GPL-3.0-or-later
#include "engine/media/video.h"

#include "engine/engine.h"
#include "engine/settings/store.h"
#include "engine/settings/usersettings.h"

#include <array>
#include <stdexcept>
#include <string>
#include <tuple>

namespace gnubase::engine
{
	namespace
	{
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
				   a.playerSize, a.playerAspect) ==
			std::tie(b.outputDevice, b.offsetMs, b.colorSpace, b.filesColorSpace, b.showTimecode, b.timecodePosition,
				b.playerSize, b.playerAspect);
	}

	Json toJson(const VideoSettings& settings)
	{
		return {{"outputDevice", settings.outputDevice}, {"offsetMs", settings.offsetMs},
			{"colorSpace", settings.colorSpace}, {"filesColorSpace", settings.filesColorSpace},
			{"showTimecode", settings.showTimecode}, {"timecodePosition", settings.timecodePosition},
			{"playerSize", settings.playerSize}, {"playerAspect", settings.playerAspect}};
	}

	VideoSettings videoSettingsFromJson(const Json& json)
	{
		VideoSettings settings;
		settings.outputDevice = oneOf(json.value("outputDevice", settings.outputDevice), {"onscreen"}, "outputDevice");
		settings.offsetMs = json.value("offsetMs", settings.offsetMs);
		if (settings.offsetMs < -10000.0 || settings.offsetMs > 10000.0)
			throw std::invalid_argument("offsetMs must be -10000 to 10000 ms");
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
		return settings;
	}

	Json videoSettingsSchema()
	{
		const Json booleanSchema = {{"type", "boolean"}};
		const Json numberSchema = {{"type", "number"}};
		return objectSchema({{"outputDevice", enumSchema({"onscreen"})},
			{"offsetMs", {{"type", "number"}, {"minimum", -10000}, {"maximum", 10000}}},
			{"colorSpace", enumSchema({"auto", "srgb", "p3d65", "none"})},
			{"filesColorSpace", enumSchema({"auto", "srgb", "p3d65", "none"})}, {"showTimecode", booleanSchema},
			{"timecodePosition", enumSchema({"topLeft", "topRight", "bottomLeft", "bottomRight"})},
			{"playerSize", enumSchema({"quarter", "half", "actual", "double", "fullscreen"})},
			{"playerAspect", enumSchema({"none", "internal", "external"})}});
	}

	void registerVideoSettingCommands(Engine& engine, settings::Store& store)
	{
		const Json settingsSchema = videoSettingsSchema();

		engine.registerCommand(
			{"video.get", 1,
				"The video output and player settings (reference manual pp. 1531-1533): the active output device, the "
				"video offset in milliseconds, the color spaces of the output device and of the project's video files, "
				"whether the video player window shows the timecode and where, and the window's size and aspect ratio "
				"mode. They are user settings (video.settings), the same in every project.",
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
	}
}
