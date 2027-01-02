// SPDX-License-Identifier: GPL-3.0-or-later
#include "engine/document/serialize.h"

#include "engine/audio/externalinstruments.h"
#include "engine/audio/fades.h"
#include "engine/document/admstructure.h"
#include "engine/document/chordpads.h"
#include "engine/document/chordtrack.h"
#include "engine/document/exportqueue.h"
#include "engine/document/hitpoints.h"
#include "engine/document/layered.h"
#include "engine/document/modulators.h"
#include "engine/document/pitchsegments.h"
#include "engine/document/stripparameters.h"

#include "engine/document/linkgroups.h"
#include "engine/document/offlineprocessing.h"
#include "engine/document/projectmodel.h"
#include "engine/document/trackvisibility.h"
#include "engine/document/warp.h"
#include "engine/media/video.h"
#include "engine/metronome/metronomesettings.h"
#include "engine/midi/articulationmaps.h"
#include "engine/midi/drummaps.h"
#include "engine/midi/drumscore.h"
#include "engine/midi/dynamics.h"
#include "engine/midi/hermode.h"
#include "engine/midi/mpeinput.h"
#include "engine/midi/patterns.h"
#include "engine/processors/builtin.h"
#include "engine/processors/drummachine.h"
#include "engine/processors/midieffects.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <initializer_list>
#include <iterator>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

namespace gnubase::engine
{
	namespace
	{
		constexpr struct
		{
			TrackType type;
			const char* name;
		} g_trackTypeNames[] = {
			{TrackType::Audio, "audio"},
			{TrackType::Instrument, "instrument"},
			{TrackType::RackInstrument, "rackInstrument"},
			{TrackType::Midi, "midi"},
			{TrackType::Folder, "folder"},
			{TrackType::Group, "group"},
			{TrackType::Effect, "effect"},
			{TrackType::Marker, "marker"},
			{TrackType::Ruler, "ruler"},
			{TrackType::Tempo, "tempo"},
			{TrackType::Signature, "signature"},
			{TrackType::Arranger, "arranger"},
			{TrackType::Transpose, "transpose"},
			{TrackType::Chord, "chord"},
			{TrackType::Vca, "vca"},
			{TrackType::Video, "video"},
		};

		constexpr struct
		{
			ControllerType type;
			const char* name;
		} g_controllerTypeNames[] = {
			{ControllerType::Control, "controller"},
			{ControllerType::PitchBend, "pitchBend"},
			{ControllerType::ChannelPressure, "channelPressure"},
			{ControllerType::PolyPressure, "polyPressure"},
			{ControllerType::Program, "program"},
			{ControllerType::SysEx, "sysEx"},
			{ControllerType::Articulation, "articulation"},
			{ControllerType::Registered, "registered"},
			{ControllerType::Assignable, "assignable"},
			{ControllerType::Text, "text"},
			{ControllerType::Lyrics, "lyrics"},
			{ControllerType::Smf, "smf"},
			{ControllerType::Dynamics, "dynamics"},
		};

		constexpr struct
		{
			ControllerCurve curve;
			const char* name;
		} g_controllerCurveNames[] = {
			{ControllerCurve::Step, "step"},
			{ControllerCurve::Ramp, "ramp"},
		};

		constexpr struct
		{
			FadeShape shape;
			const char* name;
		} g_fadeShapeNames[] = {
			{FadeShape::Linear, "linear"},
			{FadeShape::Exponential, "exponential"},
			{FadeShape::Logarithmic, "logarithmic"},
			{FadeShape::SCurve, "sCurve"},
			{FadeShape::EqualPower, "equalPower"},
		};

		constexpr struct
		{
			FadeInterpolation interpolation;
			const char* name;
		} g_fadeInterpolationNames[] = {
			{FadeInterpolation::Spline, "spline"},
			{FadeInterpolation::DampedSpline, "dampedSpline"},
			{FadeInterpolation::Linear, "linear"},
		};

		constexpr struct
		{
			AutomationTargetType type;
			const char* name;
		} g_automationTargetNames[] = {
			{AutomationTargetType::Volume, "volume"},
			{AutomationTargetType::Pan, "pan"},
			{AutomationTargetType::PanLeft, "panLeft"},
			{AutomationTargetType::PanRight, "panRight"},
			{AutomationTargetType::Instrument, "instrument"},
			{AutomationTargetType::Plugin, "plugin"},
			{AutomationTargetType::Strip, "strip"},
			{AutomationTargetType::Mute, "mute"},
			{AutomationTargetType::Controller, "controller"},
			{AutomationTargetType::PitchBend, "pitchBend"},
			{AutomationTargetType::ChannelPressure, "channelPressure"},
			{AutomationTargetType::MidiEffect, "midiEffect"},
			{AutomationTargetType::PolyPressure, "polyPressure"},
			{AutomationTargetType::SendLevel, "sendLevel"},
			{AutomationTargetType::SendOn, "sendOn"},
			{AutomationTargetType::SendPreFader, "sendPreFader"},
			{AutomationTargetType::DirectRoute, "directRoute"},
		};

		constexpr struct
		{
			AutomationShape shape;
			const char* name;
		} g_automationShapeNames[] = {
			{AutomationShape::Step, "step"},
			{AutomationShape::Linear, "linear"},
			{AutomationShape::Curve, "curve"},
		};

		constexpr struct
		{
			CrossfadeMode mode;
			const char* name;
		} g_crossfadeModeNames[] = {
			{CrossfadeMode::EqualGain, "equalGain"},
			{CrossfadeMode::EqualPower, "equalPower"},
			{CrossfadeMode::Custom, "custom"},
		};

		FadeShape shapeFrom(const Json& json)
		{
			const auto shape = fadeShapeFromName(json.get<std::string>());
			if (!shape)
				throw std::invalid_argument("unknown fade shape " + json.dump());
			return *shape;
		}

		CrossfadeMode modeFrom(const Json& json)
		{
			const auto mode = crossfadeModeFromName(json.get<std::string>());
			if (!mode)
				throw std::invalid_argument("unknown crossfade mode " + json.dump());
			return *mode;
		}

		Json colorJson(const std::string& color)
		{
			return color.empty() ? Json(nullptr) : Json(color);
		}

		std::string colorFrom(const Json& json)
		{
			return json.is_null() ? std::string() : json.get<std::string>();
		}

		// An event's or part's color: files from before #94 have none, and one that isn't #rrggbb follows the track.
		std::string eventColorFrom(const Json& item)
		{
			const Json color = item.value("color", Json());
			return color.is_string() && isColor(color.get<std::string>()) ? color.get<std::string>() : std::string();
		}

		Json timingJson(const NoteTiming& timing)
		{
			return {{"position", timing.position}, {"length", timing.length},
				{"velocity", timing.velocity / g_maxVelocity}};
		}

		uint16_t velocityFrom(const Json& json)
		{
			return static_cast<uint16_t>(std::lround(json.get<double>() * g_maxVelocity));
		}

		NoteTiming timingFrom(const Json& json)
		{
			return {json.at("position").get<time::Ticks>(), json.at("length").get<time::Ticks>(),
				velocityFrom(json.at("velocity"))};
		}

		Json eventTimingJson(const EventTiming& timing)
		{
			return {{"position", timing.position.value}, {"offset", timing.offset}, {"length", timing.length},
				{"crossfade", toJson(timing.crossfade)}};
		}

		// An audio event's quantize timing. A file from before #910 has a bare position for each state: no offset,
		// length or crossfade to put back, so resetting such an event leaves them as they are. One written while
		// #910 was in progress has no crossfade either.
		EventTiming eventTimingFrom(const Json& json, const AudioEvent& event)
		{
			if (!json.is_object())
				return {{event.position.base, json.get<int64_t>()}, event.offset, event.length, event.crossfade};
			return {{event.position.base, json.at("position").get<int64_t>()}, json.at("offset").get<time::Samples>(),
				json.at("length").get<time::Samples>(), crossfadeFromJson(json.value("crossfade", Json()))};
		}

		constexpr const char* g_base64 = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

		template <typename Map> Json toJsonArray(const Map& objects)
		{
			Json array = Json::array();
			for (const auto& entry : objects)
				array.push_back(toJson(entry.second));
			return array;
		}

		Json clipsJson(const Project& project)
		{
			Json array = Json::array();
			for (const auto& [id, clip] : project.clips)
				array.push_back(toJson(project, clip));
			return array;
		}

		// A track's pitchbend lane's semitones grid from the project file (#737, reference manual pp. 1173-1176);
		// files from before it have the defaults.
		PitchbendGrid pitchbendGridFromJson(const Json& track, ObjectId id)
		{
			const Json grid = track.value("pitchbendGrid", Json());
			if (!grid.is_object())
				return {};
			PitchbendGrid result;
			result.show = grid.value("show", false);
			result.snap = grid.value("snap", false);
			result.up = grid.value("up", 2);
			result.down = grid.value("down", -2);
			result.link = grid.value("link", true);
			if (result.up < 1 || result.up > 96 || result.down < -96 || result.down > -1)
				throw std::invalid_argument("track " + std::to_string(id) + " has a pitchbend range out of range");
			return result;
		}
	}

	std::string toBase64(const std::vector<uint8_t>& bytes)
	{
		std::string text;
		text.reserve((bytes.size() + 2) / 3 * 4);
		for (size_t i = 0; i < bytes.size(); i += 3)
		{
			const size_t left = bytes.size() - i;
			const uint32_t triple = (uint32_t{bytes[i]} << 16) | (left > 1 ? uint32_t{bytes[i + 1]} << 8 : 0) |
				(left > 2 ? uint32_t{bytes[i + 2]} : 0);
			text += g_base64[(triple >> 18) & 63];
			text += g_base64[(triple >> 12) & 63];
			text += left > 1 ? g_base64[(triple >> 6) & 63] : '=';
			text += left > 2 ? g_base64[triple & 63] : '=';
		}
		return text;
	}

	std::optional<std::vector<uint8_t>> fromBase64(const std::string& text)
	{
		if (text.size() % 4 != 0)
			return std::nullopt;
		const auto value = [](char c) -> int
		{
			const char* found = c == '\0' ? nullptr : std::strchr(g_base64, c);
			return found == nullptr ? -1 : static_cast<int>(found - g_base64);
		};
		std::vector<uint8_t> bytes;
		bytes.reserve(text.size() / 4 * 3);
		for (size_t i = 0; i < text.size(); i += 4)
		{
			const bool last = i + 4 == text.size();
			const int padding = last ? (text[i + 3] == '=' ? 1 : 0) + (text[i + 2] == '=' ? 1 : 0) : 0;
			if (padding == 1 && text[i + 3] != '=')
				return std::nullopt;
			uint32_t triple = 0;
			for (size_t j = 0; j < 4; ++j)
			{
				const int digit = j >= 4 - static_cast<size_t>(padding) ? 0 : value(text[i + j]);
				if (digit < 0)
					return std::nullopt;
				triple = (triple << 6) | static_cast<uint32_t>(digit);
			}
			// The bits after the last byte are zero, so that a state has one text.
			if ((padding == 2 && (triple & 0xFFFFU) != 0) || (padding == 1 && (triple & 0xFFU) != 0))
				return std::nullopt;
			bytes.push_back(static_cast<uint8_t>(triple >> 16));
			if (padding < 2)
				bytes.push_back(static_cast<uint8_t>(triple >> 8));
			if (padding < 1)
				bytes.push_back(static_cast<uint8_t>(triple));
		}
		return bytes;
	}

	const char* trackTypeName(TrackType type)
	{
		for (const auto& entry : g_trackTypeNames)
			if (entry.type == type)
				return entry.name;
		return "audio"; // not reached: every type is in the table
	}

	std::optional<TrackType> trackTypeFromName(const std::string& name)
	{
		for (const auto& entry : g_trackTypeNames)
			if (name == entry.name)
				return entry.type;
		return std::nullopt;
	}

	const char* controllerTypeName(ControllerType type)
	{
		for (const auto& entry : g_controllerTypeNames)
			if (entry.type == type)
				return entry.name;
		return "controller"; // not reached: every type is in the table
	}

	std::optional<ControllerType> controllerTypeFromName(const std::string& name)
	{
		for (const auto& entry : g_controllerTypeNames)
			if (name == entry.name)
				return entry.type;
		return std::nullopt;
	}

	const char* controllerCurveName(ControllerCurve curve)
	{
		for (const auto& entry : g_controllerCurveNames)
			if (entry.curve == curve)
				return entry.name;
		return "step"; // not reached: every curve is in the table
	}

	std::optional<ControllerCurve> controllerCurveFromName(const std::string& name)
	{
		for (const auto& entry : g_controllerCurveNames)
			if (name == entry.name)
				return entry.curve;
		return std::nullopt;
	}

	const char* automationTargetTypeName(AutomationTargetType type)
	{
		for (const auto& entry : g_automationTargetNames)
			if (entry.type == type)
				return entry.name;
		return "volume"; // not reached: every type is in the table
	}

	std::optional<AutomationTargetType> automationTargetTypeFromName(const std::string& name)
	{
		for (const auto& entry : g_automationTargetNames)
			if (name == entry.name)
				return entry.type;
		return std::nullopt;
	}

	bool isParameterId(const Json& json)
	{
		if (json.is_number_unsigned())
			return json.get<uint64_t>() <= UINT32_MAX;
		return json.is_number_integer() && json.get<int64_t>() >= 0 && json.get<int64_t>() <= UINT32_MAX;
	}

	const char* automationShapeName(AutomationShape shape)
	{
		for (const auto& entry : g_automationShapeNames)
			if (entry.shape == shape)
				return entry.name;
		return "linear"; // not reached: every shape is in the table
	}

	std::optional<AutomationShape> automationShapeFromName(const std::string& name)
	{
		for (const auto& entry : g_automationShapeNames)
			if (name == entry.name)
				return entry.shape;
		return std::nullopt;
	}

	const char* timeBaseName(time::TimeBase base)
	{
		return base == time::TimeBase::Musical ? "musical" : "linear";
	}

	time::TimeBase timeBaseFromName(const std::string& name)
	{
		return name == "linear" ? time::TimeBase::Linear : time::TimeBase::Musical;
	}

	const char* directionName(BusDirection direction)
	{
		return direction == BusDirection::Input ? "input" : "output";
	}

	std::vector<int> parentChannelsFromJson(const Json& json)
	{
		std::vector<int> channels;
		for (const int64_t channel : json.get<std::vector<int64_t>>())
			channels.push_back(
				channel >= 0 && channel <= std::numeric_limits<int>::max() ? static_cast<int>(channel) : -1);
		return channels;
	}

	const char* fadeShapeName(FadeShape shape)
	{
		for (const auto& entry : g_fadeShapeNames)
			if (entry.shape == shape)
				return entry.name;
		return "linear"; // not reached: every shape is in the table
	}

	std::optional<FadeShape> fadeShapeFromName(const std::string& name)
	{
		for (const auto& entry : g_fadeShapeNames)
			if (name == entry.name)
				return entry.shape;
		return std::nullopt;
	}

	std::vector<std::string> fadeInterpolationNames()
	{
		std::vector<std::string> names;
		for (const auto& entry : g_fadeInterpolationNames)
			names.emplace_back(entry.name);
		return names;
	}

	const char* fadeInterpolationName(FadeInterpolation interpolation)
	{
		for (const auto& entry : g_fadeInterpolationNames)
			if (entry.interpolation == interpolation)
				return entry.name;
		return "spline"; // not reached: every interpolation is in the table
	}

	std::optional<FadeInterpolation> fadeInterpolationFromName(const std::string& name)
	{
		for (const auto& entry : g_fadeInterpolationNames)
			if (name == entry.name)
				return entry.interpolation;
		return std::nullopt;
	}

	const char* crossfadeModeName(CrossfadeMode mode)
	{
		for (const auto& entry : g_crossfadeModeNames)
			if (entry.mode == mode)
				return entry.name;
		return "equalGain"; // not reached: every mode is in the table
	}

	std::optional<CrossfadeMode> crossfadeModeFromName(const std::string& name)
	{
		for (const auto& entry : g_crossfadeModeNames)
			if (name == entry.name)
				return entry.mode;
		return std::nullopt;
	}

	std::vector<std::string> fadeShapeNames()
	{
		std::vector<std::string> names;
		for (const auto& entry : g_fadeShapeNames)
			names.emplace_back(entry.name);
		return names;
	}

	std::vector<std::string> crossfadeModeNames()
	{
		std::vector<std::string> names;
		for (const auto& entry : g_crossfadeModeNames)
			names.emplace_back(entry.name);
		return names;
	}

	Json toJson(const Fade& fade)
	{
		Json json = {{"length", fade.length}, {"shape", fadeShapeName(fade.shape)}};
		if (fade.points.empty())
			return json;
		Json points = Json::array();
		for (const FadePoint& point : fade.points)
			points.push_back({{"position", point.position}, {"gain", point.gain}});
		json["points"] = std::move(points);
		for (const auto& entry : g_fadeInterpolationNames)
			if (entry.interpolation == fade.interpolation)
				json["interpolation"] = entry.name;
		return json;
	}

	Json toJson(const Crossfade& crossfade)
	{
		if (crossfade.from == 0)
			return nullptr;
		Json json = {{"from", crossfade.from}, {"mode", crossfadeModeName(crossfade.mode)},
			{"shape", fadeShapeName(crossfade.shape)}, {"outShape", fadeShapeName(crossfade.outShape)},
			{"length", crossfade.length}, {"outLength", crossfade.outLength}};
		// The splice points of their own, only where a fade's curve isn't halfway.
		if (crossfade.splicePoint != 0.5)
			json["splicePoint"] = crossfade.splicePoint;
		if (crossfade.outSplicePoint != 0.5)
			json["outSplicePoint"] = crossfade.outSplicePoint;
		// Each fade's points and interpolation as a fade has them, only for one with points.
		for (const bool out : {false, true})
		{
			const Json fade = toJson(crossfadeCurve(crossfade, out));
			if (fade.contains("points"))
			{
				json[out ? "outPoints" : "points"] = fade.at("points");
				json[out ? "outInterpolation" : "interpolation"] = fade.at("interpolation");
			}
		}
		return json;
	}

	Crossfade crossfadeFromJson(const Json& json)
	{
		Crossfade crossfade;
		if (json.is_null())
			return crossfade;
		crossfade.from = json.at("from").get<ObjectId>();
		crossfade.mode = modeFrom(json.at("mode"));
		crossfade.shape = shapeFrom(json.at("shape"));
		crossfade.outShape = shapeFrom(json.at("outShape"));
		crossfade.length = json.at("length").get<time::Samples>();
		crossfade.outLength = json.at("outLength").get<time::Samples>();
		const auto splicePoint = [&json](const char* key)
		{
			const double value = json.value(key, 0.5);
			if (!std::isfinite(value) || value <= 0.0 || value >= 1.0)
				throw std::invalid_argument(std::string(key) + " must be between 0 and 1");
			return value;
		};
		crossfade.splicePoint = splicePoint("splicePoint");
		crossfade.outSplicePoint = splicePoint("outSplicePoint");
		const auto curve = [&json](const char* points, const char* interpolation)
		{
			Json fade = Json::object();
			if (json.contains(points))
				fade["points"] = json.at(points);
			if (json.contains(interpolation))
				fade["interpolation"] = json.at(interpolation);
			return fadeFromJson(fade);
		};
		const Fade in = curve("points", "interpolation");
		const Fade out = curve("outPoints", "outInterpolation");
		crossfade.points = in.points;
		crossfade.interpolation = in.interpolation;
		crossfade.outPoints = out.points;
		crossfade.outInterpolation = out.interpolation;
		return crossfade;
	}

	Json toJson(const AutoFades& settings)
	{
		return {{"fadeIn", settings.fadeIn}, {"fadeOut", settings.fadeOut}, {"crossfades", settings.crossfades},
			{"length", settings.length}, {"fadeInShape", fadeShapeName(settings.fadeInShape)},
			{"fadeOutShape", fadeShapeName(settings.fadeOutShape)},
			{"crossfadeMode", crossfadeModeName(settings.crossfadeMode)},
			{"crossfadeShape", fadeShapeName(settings.crossfadeShape)}};
	}

	Json toJson(const std::vector<VolumePoint>& curve)
	{
		Json json = Json::array();
		for (const VolumePoint& point : curve)
			json.push_back({{"position", point.position}, {"volume", point.volume}, {"curve", point.curve}});
		return json;
	}

	std::vector<VolumePoint> volumeCurveFromJson(const Json& json)
	{
		std::vector<VolumePoint> curve;
		for (const Json& point : json)
			curve.push_back(
				{point.at("position").get<time::Samples>(), point.value("volume", 0.0), point.value("curve", 0.0)});
		return curve;
	}

	Fade fadeFromJson(const Json& json, const Fade& fallback)
	{
		Fade fade = fallback;
		if (json.contains("length"))
			fade.length = json.at("length").get<time::Samples>();
		if (json.contains("shape"))
		{
			fade.shape = shapeFrom(json.at("shape"));
			fade.points.clear();
		}
		if (json.contains("points"))
		{
			fade.points.clear();
			for (const Json& point : json.at("points"))
				fade.points.push_back({point.at("position").get<double>(), point.at("gain").get<double>()});
			if (!validFadePoints(fade.points))
				throw std::invalid_argument("a fade's points need positions rising from above 0 to below 1 and gains "
											"from 0 to 1, at most " +
					std::to_string(g_maxFadePoints));
		}
		if (json.contains("interpolation"))
		{
			const std::string name = json.at("interpolation").get<std::string>();
			const auto* entry = std::find_if(std::begin(g_fadeInterpolationNames), std::end(g_fadeInterpolationNames),
				[&name](const auto& item) { return name == item.name; });
			if (entry == std::end(g_fadeInterpolationNames))
				throw std::invalid_argument("unknown fade interpolation " + name);
			fade.interpolation = entry->interpolation;
		}
		if (fade.points.empty())
			fade.interpolation = FadeInterpolation::Spline; // it draws nothing without points
		return fade;
	}

	Json toJson(const AutomationSettings& settings)
	{
		return {{"showDataOnTracks", settings.showDataOnTracks},
			{"continueOnTransportJump", settings.continueOnTransportJump}, {"revealOnWrite", settings.revealOnWrite},
			{"lastTouchedParameter", settings.lastTouchedParameter}, {"returnTime", settings.returnTime},
			{"reductionLevel", settings.reductionLevel}, {"spikeDetectionRange", settings.spikeDetectionRange},
			{"freezeTrim", settings.freezeTrim}, {"suspendRead", settings.suspendRead},
			{"suspendWrite", settings.suspendWrite}};
	}

	AutomationSettings automationSettingsFrom(const Json& json, AutomationSettings settings)
	{
		if (!json.is_object())
			return settings;
		for (const auto& [name, value] : {std::pair{"showDataOnTracks", &settings.showDataOnTracks},
				 std::pair{"continueOnTransportJump", &settings.continueOnTransportJump},
				 std::pair{"revealOnWrite", &settings.revealOnWrite}})
			if (const auto found = json.find(name); found != json.end() && found->is_boolean())
				*value = found->get<bool>();
		for (const auto& [name, value, maximum] : {std::tuple{"returnTime", &settings.returnTime, 10.0},
				 std::tuple{"reductionLevel", &settings.reductionLevel, 100.0},
				 std::tuple{"spikeDetectionRange", &settings.spikeDetectionRange, 200.0}})
			if (const auto found = json.find(name); found != json.end() && found->is_number() &&
				found->get<double>() >= 0.0 && found->get<double>() <= maximum)
				*value = found->get<double>();
		// The names are the call's argument: an initializer list nested in a range-for's list dies before the loop
		// body runs (C++17).
		const auto setName = [&json](
								 const char* name, std::string& value, std::initializer_list<std::string_view> names)
		{
			if (const auto found = json.find(name); found != json.end() && found->is_string() &&
				std::find(names.begin(), names.end(), found->get<std::string>()) != names.end())
				value = found->get<std::string>();
		};
		setName("lastTouchedParameter", settings.lastTouchedParameter, {"off", "atTop", "nextAutomationTrack"});
		setName("freezeTrim", settings.freezeTrim, {"manually", "onPassEnd", "onLeavingTrimMode"});
		for (const auto& [name, groups] :
			{std::pair{"suspendRead", &settings.suspendRead}, std::pair{"suspendWrite", &settings.suspendWrite}})
		{
			const auto found = json.find(name);
			if (found == json.end() || !found->is_array())
				continue;
			groups->clear();
			for (const char* group : g_automationGroups)
				if (std::find(found->begin(), found->end(), group) != found->end())
					groups->insert(group);
		}
		return settings;
	}

	namespace
	{
		struct CcRecordDestinationName
		{
			const char* name;
			CcRecordDestination destination;
		};

		constexpr std::array<CcRecordDestinationName, 2> g_ccRecordDestinationNames = {
			{{"midiPart", CcRecordDestination::MidiPart}, {"automationTrack", CcRecordDestination::AutomationTrack}}};

		struct CcMergeModeName
		{
			const char* name;
			CcAutomationMergeMode mode;
		};

		constexpr std::array<CcMergeModeName, 5> g_ccMergeModeNames = {
			{{"useGlobalSettings", CcAutomationMergeMode::UseGlobalSettings},
				{"replace1PartRange", CcAutomationMergeMode::Replace1PartRange},
				{"replace2LastValueContinues", CcAutomationMergeMode::Replace2LastValueContinues},
				{"average", CcAutomationMergeMode::Average}, {"modulation", CcAutomationMergeMode::Modulation}}};
	}

	const char* ccRecordDestinationName(CcRecordDestination destination)
	{
		return destination == CcRecordDestination::AutomationTrack ? "automationTrack" : "midiPart";
	}

	std::optional<CcRecordDestination> ccRecordDestinationFromName(const std::string& name)
	{
		for (const CcRecordDestinationName& entry : g_ccRecordDestinationNames)
			if (name == entry.name)
				return entry.destination;
		return std::nullopt;
	}

	const char* ccMergeModeName(CcAutomationMergeMode mode)
	{
		for (const CcMergeModeName& entry : g_ccMergeModeNames)
			if (entry.mode == mode)
				return entry.name;
		return "replace1PartRange";
	}

	std::optional<CcAutomationMergeMode> ccMergeModeFromName(const std::string& name)
	{
		for (const CcMergeModeName& entry : g_ccMergeModeNames)
			if (name == entry.name)
				return entry.mode;
		return std::nullopt;
	}

	std::vector<std::string> ccGlobalMergeModeNames()
	{
		return {"replace1PartRange", "replace2LastValueContinues", "average", "modulation"};
	}

	std::vector<std::string> ccControllerMergeModeNames()
	{
		return {"useGlobalSettings", "replace1PartRange", "replace2LastValueContinues", "average", "modulation"};
	}

	Json toJson(const CcAutomationSettings& settings)
	{
		Json controllers = Json::array();
		for (const auto& [number, controller] : settings.controllers)
			controllers.push_back(
				{{"controller", number}, {"recordDestination", ccRecordDestinationName(controller.recordDestination)},
					{"mergeMode", ccMergeModeName(controller.mergeMode)}});
		return {{"recordDestinationOnConflict", ccRecordDestinationName(settings.recordDestinationOnConflict)},
			{"globalMergeMode", ccMergeModeName(settings.globalMergeMode)}, {"controllers", std::move(controllers)}};
	}

	CcAutomationSettings ccAutomationSettingsFrom(const Json& json, CcAutomationSettings settings)
	{
		if (!json.is_object())
			return settings;
		if (const auto found = json.find("recordDestinationOnConflict"); found != json.end() && found->is_string())
		{
			if (const auto destination = ccRecordDestinationFromName(found->get<std::string>()))
				settings.recordDestinationOnConflict = *destination;
			else
				throw std::invalid_argument("unknown record destination " + found->get<std::string>());
		}
		if (const auto found = json.find("globalMergeMode"); found != json.end() && found->is_string())
		{
			const auto mode = ccMergeModeFromName(found->get<std::string>());
			if (!mode || *mode == CcAutomationMergeMode::UseGlobalSettings)
				throw std::invalid_argument("unknown global merge mode " + found->get<std::string>());
			settings.globalMergeMode = *mode;
		}
		if (const auto found = json.find("controllers"); found != json.end())
		{
			if (!found->is_array())
				throw std::invalid_argument("controllers must be an array");
			settings.controllers.clear();
			for (const Json& item : *found)
			{
				if (!item.is_object() || !item.contains("controller"))
					throw std::invalid_argument("an individual controller setting needs a controller");
				const auto number = item.at("controller").get<int>();
				if (number < 0 || number > 127)
					throw std::invalid_argument("controller " + std::to_string(number) + " is not from 0 to 127");
				if (settings.controllers.count(static_cast<uint8_t>(number)) != 0)
					throw std::invalid_argument("controller " + std::to_string(number) + " is listed more than once");
				CcAutomationController controller;
				if (const auto value = item.find("recordDestination"); value != item.end() && value->is_string())
				{
					const auto destination = ccRecordDestinationFromName(value->get<std::string>());
					if (!destination)
						throw std::invalid_argument("unknown record destination " + value->get<std::string>());
					controller.recordDestination = *destination;
				}
				if (const auto value = item.find("mergeMode"); value != item.end() && value->is_string())
				{
					const auto mode = ccMergeModeFromName(value->get<std::string>());
					if (!mode)
						throw std::invalid_argument("unknown merge mode " + value->get<std::string>());
					controller.mergeMode = *mode;
				}
				settings.controllers[static_cast<uint8_t>(number)] = controller;
			}
		}
		return settings;
	}

	Json toJson(const ProjectSetup& setup)
	{
		return {{"recordFileType", setup.recordFileType}, {"recordBitDepth", setup.recordBitDepth},
			{"frameRate", time::frameRateName(setup.frameRate)}, {"startTime", setup.startTime},
			{"length", setup.length}, {"barOffset", setup.barOffset}, {"timeFormat", setup.timeFormat},
			{"hmtType", setup.hmtType}, {"hmtDepth", setup.hmtDepth}};
	}

	ProjectSetup projectSetupFromJson(const Json& json, const ProjectSetup& fallback)
	{
		ProjectSetup setup = fallback;
		const auto oneOf = [&json](const char* key, const std::string& current, const auto& names)
		{
			std::string name = json.value(key, current);
			if (std::find(names.begin(), names.end(), name) == names.end())
				throw std::invalid_argument(std::string("unknown ") + key + " " + name);
			return name;
		};
		setup.recordFileType = oneOf("recordFileType", setup.recordFileType, g_recordFileTypes);
		setup.recordBitDepth = oneOf("recordBitDepth", setup.recordBitDepth, g_recordBitDepths);
		setup.timeFormat = oneOf("timeFormat", setup.timeFormat, g_rulerTimeFormats);
		setup.hmtType = oneOf("hmtType", setup.hmtType, midi::g_hmtTypes);
		if (json.contains("frameRate"))
		{
			const std::string name = json.at("frameRate").get<std::string>();
			const std::optional<time::FrameRate> rate = time::frameRateFromName(name);
			if (!rate)
				throw std::invalid_argument("unknown frameRate " + name);
			setup.frameRate = *rate;
		}
		setup.startTime = json.value("startTime", setup.startTime);
		setup.length = json.value("length", setup.length);
		setup.barOffset = json.value("barOffset", setup.barOffset);
		setup.hmtDepth = json.value("hmtDepth", setup.hmtDepth);
		if (setup.hmtDepth < 0 || setup.hmtDepth > midi::g_hmtMaxDepth)
			throw std::invalid_argument("hmtDepth must be from 0 to 100");

		// What recording can write (AudioFileWriter): AIFF in integers, FLAC in 16 and 24 bits, Wave in every bit
		// depth, 64-bit float among them.
		const std::string& type = setup.recordFileType;
		const std::string& depth = setup.recordBitDepth;
		if (type == "aiff" && depth.rfind("int", 0) != 0)
			throw std::invalid_argument("AIFF files record 16, 24 or 32 bit, not " + depth);
		if (type == "flac" && depth != "int16" && depth != "int24")
			throw std::invalid_argument("FLAC files record 16 or 24 bit, not " + depth);
		if (!std::isfinite(setup.startTime) || setup.startTime < 0.0 || setup.startTime >= g_maxProjectLength)
			throw std::invalid_argument("startTime must be from 0 to less than 24 hours (86400 seconds)");
		if (!std::isfinite(setup.length) || setup.length <= 0.0 || setup.length > g_maxProjectLength)
			throw std::invalid_argument("length must be more than 0 and at most 24 hours (86400 seconds)");
		if (setup.barOffset < -9999 || setup.barOffset > 9999)
			throw std::invalid_argument("barOffset must be from -9999 to 9999");
		return setup;
	}

	AutoFades autoFadesFromJson(const Json& json, const AutoFades& fallback)
	{
		AutoFades settings = fallback;
		settings.fadeIn = json.value("fadeIn", settings.fadeIn);
		settings.fadeOut = json.value("fadeOut", settings.fadeOut);
		settings.crossfades = json.value("crossfades", settings.crossfades);
		settings.length = json.value("length", settings.length);
		if (json.contains("fadeInShape"))
			settings.fadeInShape = shapeFrom(json.at("fadeInShape"));
		if (json.contains("fadeOutShape"))
			settings.fadeOutShape = shapeFrom(json.at("fadeOutShape"));
		if (json.contains("crossfadeMode"))
			settings.crossfadeMode = modeFrom(json.at("crossfadeMode"));
		if (json.contains("crossfadeShape"))
			settings.crossfadeShape = shapeFrom(json.at("crossfadeShape"));
		return settings;
	}

	const char* markerTypeName(MarkerType type)
	{
		return type == MarkerType::Cycle ? "cycle" : "position";
	}

	std::optional<MarkerType> markerTypeFromName(const std::string& name)
	{
		if (name == "position")
			return MarkerType::Position;
		if (name == "cycle")
			return MarkerType::Cycle;
		return std::nullopt;
	}

	void changeHardwareRouting(Bus& bus, const Json& json)
	{
		static_assert(std::tuple_size_v<decltype(HardwareRouting::destinations)> + 1 == g_maxDirectRoutes);
		const auto require = [](bool condition, const char* message)
		{
			if (!condition)
				throw std::invalid_argument(message);
		};
		require(hasHardwareRouting(bus), "direct routing needs a top-level output bus");
		HardwareRouting& routing = bus.directRouting;
		routing.summing = json.value("summing", routing.summing);
		for (const Json& item : json.value("routes", Json::array()))
		{
			const int slot = item.at("slot").get<int>();
			require(slot >= 1 && slot <= static_cast<int>(g_maxDirectRoutes), "slot must be 1 to 8");
			if (slot == 1)
			{
				if (item.contains("ports"))
					bus.ports = item.at("ports").get<std::vector<std::string>>();
				if (item.contains("format"))
					require(item.at("format") == formatName(bus.format), "slot 1 has the bus's format");
			}
			else
			{
				HardwareRoute& route = routing.destinations[static_cast<size_t>(slot - 2)];
				if (item.contains("format"))
				{
					const auto format = formatFromName(item.at("format").get<std::string>());
					if (!format.has_value() || *format == ChannelFormat::None)
						throw std::invalid_argument("route needs an audio format");
					route.format = format.value();
				}
				if (item.contains("ports"))
					route.ports = item.at("ports").get<std::vector<std::string>>();
				require(route.ports.empty() || route.ports.size() == static_cast<size_t>(channelCount(route.format)),
					"direct route ports need one name per channel of its format, or [] to clear the mapping");
				if (route.ports.empty())
					routing.actives &= static_cast<uint8_t>(~(1u << (slot - 1)));
			}
			const auto bit = static_cast<uint8_t>(1u << (slot - 1));
			if (item.contains("active"))
			{
				const bool active = item.at("active").get<bool>();
				require(!active || slot == 1 || !routing.destinations[static_cast<size_t>(slot - 2)].ports.empty(),
					"an active route needs a hardware mapping");
				if (active && !routing.summing)
					routing.actives = bit;
				else if (active)
					routing.actives |= bit;
				else
					routing.actives &= static_cast<uint8_t>(~bit);
			}
		}
		if (!routing.summing)
			routing.actives = routing.actives == 0 ? 1 : static_cast<uint8_t>(routing.actives & -routing.actives);
	}

	namespace
	{
		// The side-chain sources of a strip or an instrument under a key, which JSON has only if there are any.
		void addSideChain(Json& json, const char* key, const std::vector<SideChainSource>& sources)
		{
			for (const SideChainSource& source : sources)
			{
				Json item = {{"input", source.input}, {"channel", source.channel}, {"level", source.level},
					{"preFader", source.preFader}};
				if (!source.enabled)
					item["enabled"] = false;
				json[key].push_back(std::move(item));
			}
		}
	}

	Json toJson(const Bus& bus)
	{
		Json speakerNames = Json::array(); // "L", "R" and so on, by channel
		for (const Speaker speaker : speakers(bus.format))
			speakerNames.push_back(speakerName(speaker));
		Json json = {{"id", bus.id}, {"name", bus.name}, {"direction", directionName(bus.direction)},
			{"format", formatName(bus.format)}, {"channels", channelCount(bus.format)}, {"speakers", speakerNames},
			{"ports", bus.ports}, {"parent", bus.parent}, {"parentChannels", bus.parentChannels},
			{"mainMix", bus.mainMix}, {"volume", bus.volume}, {"writeAutomation", bus.writeAutomation}};
		json.update(toJson(bus.sections, true));
		addSideChain(json, "stripSideChain", bus.stripSideChain);
		if (bus.parent == 0)
		{
			json["slots"] = bus.slots;
			json["preFaderSlots"] = bus.preFaderSlots;
			if (bus.direction == BusDirection::Output)
			{
				Json routes = Json::array({{{"slot", 1}, {"format", formatName(bus.format)}, {"ports", bus.ports},
					{"active", (bus.directRouting.actives & 1u) != 0}}});
				for (size_t slot = 1; slot < g_maxDirectRoutes; ++slot)
				{
					const HardwareRoute& route = bus.directRouting.destinations[slot - 1];
					routes.push_back({{"slot", slot + 1}, {"format", formatName(route.format)}, {"ports", route.ports},
						{"active", (bus.directRouting.actives & (1u << slot)) != 0}});
				}
				json["directRouting"] = {{"summing", bus.directRouting.summing}, {"routes", std::move(routes)}};
			}
		}
		return json;
	}

	std::vector<int> soloLanesFromJson(const Json& json)
	{
		std::set<int> lanes;
		if (json.is_array())
			for (const Json& lane : json)
				if (lane.is_number_integer() && lane.get<int64_t>() >= 0 && lane.get<int64_t>() <= 1000)
					lanes.insert(lane.get<int>());
		return {lanes.begin(), lanes.end()};
	}

	Json toJson(const Track& track)
	{
		Json json = {{"id", track.id}, {"type", trackTypeName(track.type)}, {"name", track.name},
			{"color", colorJson(track.color)}, {"timeBase", timeBaseName(track.timeBase)}, {"parent", track.parent},
			{"channel", track.channel}, {"autoFades", track.autoFades ? toJson(*track.autoFades) : Json(nullptr)},
			{"enabled", track.enabled}, {"picture", track.picture}, {"frozen", nullptr}, {"drumMap", track.drumMap},
			{"articulationMap", track.articulationMap}, {"nameList", track.nameList},
			{"pitchbendGrid",
				{{"show", track.pitchbendGrid.show}, {"snap", track.pitchbendGrid.snap}, {"up", track.pitchbendGrid.up},
					{"down", track.pitchbendGrid.down}, {"link", track.pitchbendGrid.link}}},
			{"dynamicsMapping", midi::dynamicsMappingJson(track.dynamicsMapping)}, {"groupEditing", track.groupEditing},
			{"lock", track.lock}, {"showClickPatterns", track.showClickPatterns},
			{"showThumbnails", track.showThumbnails}, {"showFrameNumbers", track.showFrameNumbers},
			{"writeAutomation", track.writeAutomation}, {"trimAutomation", track.trimAutomation}, {"mute", track.mute},
			{"solo", track.solo}, {"eventType", track.patternEvents ? "pattern" : "midiPart"},
			{"extension",
				track.extension.plugin.empty()
					? Json(nullptr)
					: Json{{"plugin", track.extension.plugin}, {"name", track.extension.name}}}};
		if (track.type == TrackType::Audio)
			json["recordFolder"] = track.recordFolder;
		Json quickControls = Json::array();
		for (size_t slot = 0; slot < g_maxQuickControls; ++slot)
		{
			const std::optional<AutomationTarget>& assigned = track.quickControls.at(slot);
			quickControls.push_back(assigned ? toJson(*assigned) : Json(nullptr));
			if (assigned && track.quickControlTracks.at(slot) != 0) // another track's parameter (p. 1012)
				quickControls.back()["track"] = track.quickControlTracks.at(slot);
		}
		json["quickControls"] = std::move(quickControls);
		if (track.frozen)
			json["frozen"] = {{"path", track.frozen->path}, {"sampleRate", track.frozen->sampleRate},
				{"channels", track.frozen->channels}, {"length", track.frozen->length},
				{"inserts", track.frozen->inserts}, {"strip", track.frozen->strip}};
		if (track.type == TrackType::Ruler)
		{
			json["timeFormat"] = track.timeFormat;
			json["timeOffset"] = track.timeOffset;
			json["timeOffsetOn"] = track.timeOffsetOn;
		}
		if (hasLanes(track.type))
			json["soloLanes"] = track.soloLanes;
		if (hasVersions(track.type))
		{
			// The versions without their events and parts, which toJson(const Project&) has.
			Json versions = Json::array();
			for (const TrackVersion& version : versionsOf(track))
				versions.push_back({{"id", version.id}, {"name", version.name}});
			json["versions"] = std::move(versions);
			json["activeVersion"] = track.activeVersion;
		}
		return json;
	}

	Json toJson(const Send& send)
	{
		Json json = {{"destination", send.destination}, {"on", send.on}, {"level", send.level},
			{"preFader", send.preFader}, {"pan", send.pan}, {"panLeft", send.panLeft}, {"panRight", send.panRight},
			{"panner", send.panner == StereoPanner::Combined ? "combined" : "balance"}, {"linkPan", send.linkPan}};
		if (!(send.surround == SurroundPan{}))
			json["surround"] = pannerSurroundToJson(send.surround);
		if (!(send.speakers == SpeakerStates{}))
			json["speakerStates"] = speakerStatesToJson(send.speakers);
		if (send.destination != 0 && send.sideChainInput != 0)
			json["sideChainInput"] = send.sideChainInput;
		return json;
	}

	uint32_t sideChainInputFromJson(const Json& route)
	{
		const auto input = route.value("sideChainInput", uint32_t{0}); // files from before it had only the first
		const bool strip = input >= g_stripSideChainInput && input - g_stripSideChainInput < g_stripSideChains.size();
		return input < g_maxSideChainInputs || strip ? input : 0;
	}

	Json toJson(const CueMix& cue)
	{
		return {{"id", cue.id}, {"slot", cue.slot}, {"name", cue.name}, {"format", formatName(cue.format)},
			{"channels", channelCount(cue.format)}, {"ports", cue.ports}};
	}

	Json directRoutingJson(const Channel& channel, uint8_t actives)
	{
		Json routes = Json::array();
		if (channel.format != ChannelFormat::None)
			for (size_t slot = 0; slot < g_maxDirectRoutes; ++slot)
			{
				const ObjectId destination = slot == 0 ? channel.output : channel.directRouting.destinations[slot - 1];
				Json route = {{"destination", destination}, {"active", ((actives >> slot) & 1) != 0}};
				if (const uint32_t input = channel.directRouting.sideChainInputs[slot]; destination != 0 && input != 0)
					route["sideChainInput"] = input;
				routes.push_back(std::move(route));
			}
		return {{"summing", channel.format != ChannelFormat::None && channel.directRouting.summing},
			{"routes", std::move(routes)}};
	}

	Json toJson(const Channel& channel)
	{
		const auto list = [](const std::map<uint32_t, double>& values)
		{
			Json items = Json::array();
			for (const auto& [parameter, value] : values)
				items.push_back({{"parameter", parameter}, {"value", value}});
			return items;
		};
		Json parameters = list(channel.instrumentParameters);
		Json json = {{"id", channel.id}, {"track", channel.track}, {"format", formatName(channel.format)},
			{"channels", channelCount(channel.format)}, {"input", channel.input},
			{"inputChannel", channel.inputChannel ? Json(*channel.inputChannel) : Json(nullptr)},
			{"output", channel.output}, {"instrument", channel.instrument},
			{"instrumentActive", channel.instrumentActive}, {"instrumentBypass", channel.instrumentBypass},
			{"instrumentParameters", std::move(parameters)}, {"sample", channel.sample},
			{"settingsB", channel.settingsB},
			{"otherParameters", channel.otherParameters ? list(*channel.otherParameters) : Json(nullptr)},
			{"volume", channel.volume}, {"pan", channel.pan},
			{"panner", channel.panner == StereoPanner::Combined ? "combined" : "balance"},
			{"channelPanner", channelPannerName(channel.channelPanner)}, {"panLeft", channel.panLeft},
			{"panRight", channel.panRight}, {"panBypass", channel.panBypass},
			{"midiVolume", channel.midiVolume ? Json(*channel.midiVolume) : Json(nullptr)},
			{"midiPan", channel.midiPan ? Json(*channel.midiPan) : Json(nullptr)},
			{"program", channel.program ? Json(*channel.program) : Json(nullptr)},
			{"bank", channel.bank ? Json(*channel.bank) : Json(nullptr)},
			{"midiChannel", channel.midiChannel ? Json(*channel.midiChannel) : Json(nullptr)},
			{"device", channel.device}, {"midiPort", channel.midiPort}, {"monitor", channel.monitor},
			{"recordEnable", channel.armed()}, {"midiInput", channel.midiInput},
			{"latencyCompensation", channel.latencyCompensation}, {"delay", channel.delay}, {"mute", channel.mute},
			{"solo", channel.solo}, {"soloDefeat", channel.soloDefeat}, {"listen", channel.listen},
			{"slots", channel.slots}, {"preFaderSlots", channel.preFaderSlots}, {"notes", channel.notes},
			{"modifiers", toJson(channel.modifiers)}, {"midiInserts", toJson(channel.midiInserts, false)},
			{"midiSends", toJson(channel.midiSends, true)},
			{"inputTransformer", midi::toJson(channel.inputTransformer)},
			{"noteExpression", toJson(channel.noteExpression)}};
		json.update(toJson(channel.sections));
		Json sends = Json::array();
		if (channel.format != ChannelFormat::None)
			for (const Send& send : channel.sends)
				sends.push_back(toJson(send));
		json["sends"] = std::move(sends);
		Json cueSends = Json::array();
		if (channel.format != ChannelFormat::None)
		{
			json["cueSendsBypass"] = channel.cueSendsBypass;
			for (size_t slot = 0; slot < g_maxCueMixes; ++slot)
			{
				const CueSend& send = channel.cueSends[slot];
				Json item = {{"cue", slot + 1}, {"on", send.on}, {"level", send.level}, {"pan", send.pan},
					{"preFader", send.preFader}};
				if (!(send.surround == SurroundPan{}))
					item["surround"] = pannerSurroundToJson(send.surround);
				if (!(send.speakers == SpeakerStates{}))
					item["speakerStates"] = speakerStatesToJson(send.speakers);
				if (!(send.converter == FormatConverter{}))
					item["converter"] = formatConverterToJson(send.converter);
				cueSends.push_back(std::move(item));
			}
		}
		json["cueSends"] = std::move(cueSends);
		json["directRouting"] = directRoutingJson(channel, channel.directRouting.actives);
		if (const uint32_t input = channel.directRouting.sideChainInputs[0]; channel.output != 0 && input != 0)
			json["outputSideChainInput"] = input; // directRouting's first slot has it too, as it has the output
		Json pads = Json::array();
		for (const auto& [pad, drum] : channel.pads)
			pads.push_back({{"pad", pad}, {"name", drum.name}, {"sample", drum.sample}, {"sound", drum.sound},
				{"color", drum.color}});
		json["pads"] = std::move(pads);
		if (channel.instrumentSideChainEnabled.has_value())
			json["instrumentSideChainEnabled"] = *channel.instrumentSideChainEnabled;
		addSideChain(json, "instrumentSideChain", channel.instrumentSideChain);
		addSideChain(json, "stripSideChain", channel.stripSideChain);
		if (channel.instrumentOutput.channel != 0)
			json["instrumentOutput"] = {
				{"channel", channel.instrumentOutput.channel}, {"output", channel.instrumentOutput.output}};
		if (channel.instrumentState)
			json["instrumentState"] = toBase64(*channel.instrumentState);
		if (channel.otherInstrumentState)
			json["otherInstrumentState"] = toBase64(*channel.otherInstrumentState);
		return json;
	}

	Json toJson(const Slot& slot)
	{
		Json parameters = Json::array();
		for (const auto& [parameter, value] : slot.parameters)
			parameters.push_back({{"parameter", parameter}, {"value", value}});
		Json json = {{"id", slot.id}, {"channel", slot.channel}, {"plugin", slot.plugin}, {"name", slot.name},
			{"bypass", slot.bypass}, {"active", slot.active}, {"parameters", std::move(parameters)}};
		if (slot.splitLeft != 0 || slot.splitRight != 0)
			json["split"] = {{"left", slot.splitLeft}, {"right", slot.splitRight}};
		if (slot.sideChainEnabled.has_value())
			json["sideChainEnabled"] = *slot.sideChainEnabled;
		if (!slot.sideChain.empty())
		{
			Json sideChain = Json::array();
			for (const SideChainSource& source : slot.sideChain)
			{
				Json item = {{"input", source.input}, {"channel", source.channel}, {"level", source.level},
					{"preFader", source.preFader}};
				if (!source.enabled)
					item["enabled"] = false;
				sideChain.push_back(std::move(item));
			}
			json["sideChain"] = std::move(sideChain);
		}
		if (slot.state)
			json["state"] = toBase64(*slot.state);
		if (slot.settingsB || slot.otherParameters.has_value() || slot.otherState)
		{
			json["settingsB"] = slot.settingsB;
			if (slot.otherParameters.has_value())
			{
				Json other = Json::array();
				for (const auto& [parameter, value] : *slot.otherParameters)
					other.push_back({{"parameter", parameter}, {"value", value}});
				json["otherParameters"] = std::move(other);
			}
			if (slot.otherState)
				json["otherState"] = toBase64(*slot.otherState);
			if (!slot.otherValues.empty())
			{
				Json values = Json::array();
				for (const auto& [parameter, value] : slot.otherValues)
					values.push_back(
						{{"parameter", parameter}, {"value", value.value}, {"fromPlugin", value.fromPlugin}});
				json["otherValues"] = std::move(values);
			}
		}
		return json;
	}

	Json toJson(const MediaFile& media)
	{
		Json json = {{"id", media.id}, {"path", media.path}, {"sampleRate", media.sampleRate},
			{"channels", media.channels}, {"length", media.length}};
		if (media.video)
			json["video"] = toJson(*media.video);
		return json;
	}

	Json toJson(const ClipRegion& region)
	{
		return {{"id", region.id}, {"name", region.name}, {"start", region.start}, {"end", region.end}};
	}

	Json frameJson(double frame)
	{
		return frame == std::floor(frame) ? Json(static_cast<time::Samples>(frame)) : Json(frame);
	}

	Json toJson(const OfflineProcess& process)
	{
		Json result = {{"id", process.id}, {"type", process.type}, {"bypass", process.bypass},
			{"start", frameJson(process.start.frame)}, {"end", frameJson(process.end.frame)},
			{"settings", Json::parse(process.settings)}};
		for (const auto& [name, position] :
			{std::pair{"startSilence", &process.start}, std::pair{"endSilence", &process.end}})
			if (position->silence != 0)
				result[name] = {{"process", position->silence}, {"offset", frameJson(position->offset)}};
		return result;
	}

	OfflineProcess offlineProcessFromJson(const Json& json, time::Samples sourceLength)
	{
		OfflineProcess process{json.value("id", ObjectId{0}), json.at("type").get<std::string>(),
			json.value("bypass", false), {json.value("start", 0.0), 0, 0.0},
			{json.value("end", static_cast<double>(sourceLength)), 0, 0.0},
			json.value("settings", Json::object()).dump()};
		for (const auto& [name, position] :
			{std::pair{"startSilence", &process.start}, std::pair{"endSilence", &process.end}})
			if (const auto found = json.find(name); found != json.end() && found->is_object())
			{
				position->silence = found->value("process", ObjectId{0});
				position->offset = found->value("offset", 0.0);
			}
		return process;
	}

	Json toJson(const Project& project, const Clip& clip)
	{
		Json regions = Json::array();
		for (const ClipRegion& region : clip.regions)
			regions.push_back(toJson(region));
		// Whether each hitpoint counts is for clients; loading works it out again.
		Json hitpoints = Json::array();
		const std::vector<bool> active = activeHitpoints(project, clip);
		for (size_t i = 0; i < clip.hitpoints.size(); ++i)
		{
			const Hitpoint& hitpoint = clip.hitpoints[i];
			hitpoints.push_back(
				{{"position", hitpoint.position}, {"peak", hitpoint.peak}, {"intensity", hitpoint.intensity},
					{"locked", hitpoint.locked}, {"disabled", hitpoint.disabled}, {"active", active[i]}});
		}
		const HitpointFilter& filter = clip.hitpointFilter;
		// Where each process's section is in the clip as it plays now, and how long it is before and after the process,
		// is for clients too.
		Json processes = Json::array();
		if (const auto source = project.media.find(clip.sourceMedia); source != project.media.end())
		{
			const OfflineMediaMap media = offlineMedia(project, clip.processes);
			const OfflineFrames frames(clip.processes, source->second.length, source->second.sampleRate, &media);
			OfflineFrames before({}, source->second.length, source->second.sampleRate, &media);
			const auto clipFrame = [&](const OfflinePosition& position)
			{
				if (const std::optional<double> at = frames.resolve(position))
					return std::clamp<time::Samples>(std::llround(*at), 0, frames.length);
				return std::clamp<time::Samples>(std::llround(position.frame), 0, frames.length);
			};
			for (const OfflineProcess& process : clip.processes)
			{
				Json json = toJson(process);
				json["clipStart"] = clipFrame(process.start);
				json["clipEnd"] = clipFrame(process.end);
				const OfflineFrames::Change section = before.section(process);
				json["inputLength"] = section.end - section.start;
				json["outputLength"] = section.length;
				if (!process.bypass)
					before.add(process);
				processes.push_back(std::move(json));
			}
		}
		Json result = {{"id", clip.id}, {"name", clip.name}, {"media", clip.media}, {"sourceMedia", clip.sourceMedia},
			{"processes", std::move(processes)}, {"fadeIn", toJson(clip.fadeIn)}, {"fadeOut", toJson(clip.fadeOut)},
			{"folder", clip.folder}, {"trash", clip.trash},
			{"snapPoint", clip.snapPoint ? Json(*clip.snapPoint) : Json(nullptr)}, {"regions", std::move(regions)},
			{"hitpoints", std::move(hitpoints)},
			{"hitpointFilter",
				{{"threshold", filter.threshold}, {"intensity", filter.intensity},
					{"minimumLength", filter.minimumLength}, {"beats", hitpointBeatsText(filter.beats)},
					{"beatsTolerance", filter.beatsTolerance}}},
			{"warp", toJson(clip.warp)}};
		if (clip.fadedIn)
			result["fadedIn"] = true;
		if (clip.fadedOut)
			result["fadedOut"] = true;
		if (clip.pitchBypass)
			result["pitchBypass"] = true;
		if (!clip.pitchSegments.empty())
		{
			Json& segments = result["pitchSegments"] = Json::array();
			for (const ClipPitchSegment& segment : clip.pitchSegments)
				segments.push_back(toJson(segment));
		}
		return result;
	}

	namespace
	{
		Json markersJson(const std::vector<WarpMarker>& markers)
		{
			Json json = Json::array();
			for (const WarpMarker& marker : markers)
				json.push_back({{"position", marker.position}, {"target", marker.target}});
			return json;
		}

		// Markers out of order are left out, as the commands never make them.
		std::vector<WarpMarker> markersFrom(const Json& json)
		{
			std::vector<WarpMarker> markers;
			for (const Json& marker : json)
			{
				const WarpMarker read{
					marker.at("position").get<time::Samples>(), marker.at("target").get<time::Samples>()};
				if (read.position > 0 && read.target > 0 &&
					(markers.empty() ||
						(read.position > markers.back().position && read.target > markers.back().target)))
					markers.push_back(read);
			}
			return markers;
		}
	}

	Json toJson(const ClipWarp& warp)
	{
		Json beats = Json::array();
		for (const BeatEdit& beat : warp.beats)
			beats.push_back({{"beat", beat.beat}, {"frame", beat.frame}});
		Json markers = markersJson(warp.markers);
		Json json = {{"musical", warp.musical}, {"tempo", warp.tempo}, {"beatsPerBar", warp.beatsPerBar},
			{"gridStart", warp.gridStart}, {"beats", std::move(beats)}, {"markers", std::move(markers)},
			{"stretch", warp.stretch}, {"preset", warp.preset}, {"window", warp.window}, {"smear", warp.smear},
			{"formantShift", warp.formantShift}};
		if (warp.quantizeOrigin)
			json["quantizeOrigin"] = {{"original", markersJson(warp.quantizeOrigin->original)},
				{"quantized", markersJson(warp.quantizeOrigin->quantized)}};
		if (!warp.created.empty())
			json["created"] = warp.created;
		return json;
	}

	ClipWarp clipWarpFromJson(const Json& json)
	{
		ClipWarp warp;
		warp.musical = json.value("musical", false);
		warp.tempo = std::clamp(json.value("tempo", 0.0), 0.0, g_maxMovedTempo);
		warp.beatsPerBar = std::clamp(json.value("beatsPerBar", 4), 1, 64);
		warp.gridStart = json.value("gridStart", time::Samples{0});
		warp.preset = json.value("preset", std::string("quality"));
		const dsp::StretchLimits limits = realtimeLimits(warp);
		warp.stretch = std::clamp(json.value("stretch", 1.0), limits.minRatio, limits.maxRatio); // before #2872: 1
		// Files from before #1858 have none of these.
		const ClipWarp none;
		warp.window = std::clamp(json.value("window", none.window), dsp::g_minSpectralWindow, dsp::g_maxSpectralWindow);
		warp.smear = std::clamp(json.value("smear", none.smear), 0.0, 100.0);
		warp.formantShift =
			std::clamp(json.value("formantShift", none.formantShift), -dsp::g_maxFormantShift, dsp::g_maxFormantShift);
		// Edits and markers out of order are left out, as the commands never make them.
		for (const Json& beat : json.value("beats", Json::array()))
		{
			const BeatEdit read{beat.at("beat").get<int64_t>(), beat.at("frame").get<time::Samples>()};
			if (warp.beats.empty() || (read.beat > warp.beats.back().beat && read.frame > warp.beats.back().frame))
				warp.beats.push_back(read);
		}
		warp.markers = markersFrom(json.value("markers", Json::array()));
		if (const auto origin = json.find("quantizeOrigin"); origin != json.end()) // files from before #145
			warp.quantizeOrigin =
				WarpQuantizeOrigin{markersFrom(origin->at("original")), markersFrom(origin->at("quantized"))};
		warp.created = json.value("created", std::vector<time::Samples>()); // files from before #1579
		return warp;
	}

	Json toJson(const PoolFolder& folder)
	{
		return {{"id", folder.id}, {"name", folder.name}, {"parent", folder.parent}};
	}

	Json toJson(const AudioEvent& event)
	{
		Json json = {{"id", event.id}, {"track", event.track}, {"clip", event.clip}, {"name", event.name},
			{"position", event.position.value}, {"offset", event.offset}, {"length", event.length},
			{"volume", event.volume}, {"mute", event.mute}, {"lock", event.lock}, {"invertPhase", event.invertPhase},
			{"fadeIn", toJson(event.fadeIn)}, {"fadeOut", toJson(event.fadeOut)},
			{"crossfade", toJson(event.crossfade)}, {"snapPoint", event.snapPoint ? Json(*event.snapPoint) : Json()},
			{"color", colorJson(event.color)}, {"part", event.part}, {"lane", event.lane},
			{"volumeCurve", toJson(event.volumeCurve)}, {"front", event.front}, {"rank", event.rank},
			{"rootKey", rootKeyName(event.rootKey)}, {"globalTranspose", event.independent ? "independent" : "follow"},
			{"transpose", event.transpose}, {"group", event.group}};
		// Only an origin in the event's time base still counts (#145): one from before the track's time base changed
		// is gone, as the event isn't where quantizing put it.
		if (const auto& origin = event.quantizeOrigin; origin &&
			origin->original.position.base == event.position.base &&
			origin->quantized.position.base == event.position.base)
			json["quantizeOrigin"] = {
				{"original", eventTimingJson(origin->original)}, {"quantized", eventTimingJson(origin->quantized)}};
		if (const auto& origin = event.sliceOrigin; origin && origin->timing.position.base == event.position.base)
			json["sliceOrigin"] = {{"timing", eventTimingJson(origin->timing)},
				{"snapPoint", origin->snapPoint ? Json(*origin->snapPoint) : Json()},
				{"fadeOut", toJson(origin->fadeOut)}};
		if (event.slicedFrom != 0)
			json["slicedFrom"] = event.slicedFrom;
		return json;
	}

	Json toJson(const AudioPart& part)
	{
		return {{"id", part.id}, {"track", part.track}, {"name", part.name}, {"position", part.position.value},
			{"length", part.length}, {"mute", part.mute}, {"lock", part.lock}, {"color", colorJson(part.color)},
			{"lane", part.lane}, {"shared", part.shared}, {"group", part.group}};
	}

	Json toJson(const NoteLyric& lyric)
	{
		Json json = Json::object();
		if (!lyric.text.empty())
			json["text"] = lyric.text;
		if (lyric.hyphen)
			json["hyphen"] = true;
		if (lyric.extender)
			json["extender"] = true;
		if (!lyric.language.empty())
			json["language"] = lyric.language;
		if (!lyric.phonemes.empty())
			json["phonemes"] = lyric.phonemes;
		return json;
	}

	NoteLyric lyricFromJson(const Json& json, const std::string& name)
	{
		if (!json.is_object())
			throw std::invalid_argument(name + " must be an object");
		NoteLyric lyric;
		const auto text = [&json, &name](const char* key)
		{
			const std::string value = json.value(key, std::string());
			if (value.size() > 256)
				throw std::invalid_argument(name + "." + key + " must be at most 256 bytes");
			return value;
		};
		try
		{
			lyric.text = text("text");
			lyric.language = text("language");
			lyric.phonemes = text("phonemes");
			lyric.hyphen = json.value("hyphen", false);
			lyric.extender = json.value("extender", false);
		}
		catch (const Json::type_error&)
		{
			throw std::invalid_argument(name + " has a value of the wrong type");
		}
		return lyric;
	}

	Json lyricSchema()
	{
		const Json text = {{"type", "string"}};
		const Json flag = {{"type", "boolean"}};
		return {{"type", "object"}, {"additionalProperties", false},
			{"properties",
				{{"text", text}, {"hyphen", flag}, {"extender", flag}, {"language", text}, {"phonemes", text}}}};
	}

	Json toJson(const Note& note)
	{
		Json json = {{"id", note.id}, {"position", note.position}, {"length", note.length}, {"pitch", note.pitch},
			{"velocity", note.velocity / g_maxVelocity}, {"releaseVelocity", note.releaseVelocity / g_maxVelocity},
			{"channel", note.channel}};
		if (note.origin)
			json["origin"] = {
				{"original", timingJson(note.origin->original)}, {"quantized", timingJson(note.origin->quantized)}};
		if (note.probability != 1.0) // the defaults are left out
			json["probability"] = note.probability;
		if (note.velocityVariance != 0.0)
			json["velocityVariance"] = note.velocityVariance;
		if (note.voice >= 0) // -1 (none assigned) is left out
			json["voice"] = note.voice;
		if (note.mute)
			json["mute"] = true;
		if (!note.articulations.empty())
			json["articulations"] = note.articulations;
		if (!note.mutedArticulations.empty())
			json["mutedArticulations"] = note.mutedArticulations;
		if (!note.lyric.empty())
			json["lyric"] = toJson(note.lyric);
		if (!note.expressions.empty())
		{
			Json& points = json["expressions"] = Json::array();
			for (const ExpressionPoint& point : note.expressions)
				points.push_back(
					{{"type", expressionTypeName(point.type)}, {"position", point.position}, {"value", point.value}});
		}
		if (note.releaseLength > 0)
			json["releaseLength"] = note.releaseLength;
		return json;
	}

	Json toJson(const Controller& controller)
	{
		Json json = {
			{"id", controller.id}, {"position", controller.position}, {"type", controllerTypeName(controller.type)}};
		if (controller.quantizeOrigin)
			json["quantizeOrigin"] = {{"position", controller.quantizeOrigin->position},
				{"movedTo", controller.quantizeOrigin->movedTo}, {"note", controller.quantizeOrigin->note}};
		if (controller.muted)
			json["muted"] = true;
		if (canCurve(controller.type) && controller.curve != ControllerCurve::Step)
			json["curve"] = controllerCurveName(controller.curve);
		if (canCurve(controller.type) && controller.bend != 0.0)
			json["bend"] = controller.bend;
		switch (controller.type)
		{
		case ControllerType::Control:
		case ControllerType::PolyPressure:
		case ControllerType::Registered:
		case ControllerType::Assignable:
			json["number"] = controller.number;
			json["value"] = controller.value / g_maxControllerValue;
			break;
		case ControllerType::PitchBend:
		case ControllerType::ChannelPressure:
			json["value"] = controller.value / g_maxControllerValue;
			break;
		case ControllerType::Program:
			json["number"] = controller.number;
			if (controller.value != g_noBank)
				json["bank"] = controller.value;
			break;
		case ControllerType::SysEx:
			json["data"] = controller.data;
			return json;
		case ControllerType::Articulation:
			json["articulation"] = controller.articulation;
			json["reset"] = controller.value != 0;
			return json;
		case ControllerType::Dynamics:
			json["dynamics"] = midi::dynamicsName(controller.number);
			return json;
		case ControllerType::Text:
		case ControllerType::Lyrics:
			json["text"] = std::string(controller.data.begin(), controller.data.end());
			return json;
		case ControllerType::Smf:
			json["number"] = controller.number;
			json["data"] = controller.data;
			return json;
		}
		json["channel"] = controller.channel;
		return json;
	}

	Controller controllerFromJson(const Json& json)
	{
		Controller controller;
		controller.type =
			controllerTypeFromName(json.value("type", std::string("controller"))).value_or(ControllerType::Control);
		// Only what the type uses; the rest stays zero, as toJson leaves it out.
		const ControllerType type = controller.type;
		if (const auto origin = json.find("quantizeOrigin"); origin != json.end())
		{
			if (!origin->is_object() || !origin->contains("position") || !origin->contains("movedTo") ||
				!origin->contains("note"))
				throw std::invalid_argument("a controller's quantizeOrigin needs position, movedTo and note");
			const ControllerQuantizeOrigin parsed{origin->at("position").get<time::Ticks>(),
				origin->at("movedTo").get<time::Ticks>(), origin->at("note").get<ObjectId>()};
			// The positions may lie before the part's start, where a split or sizing moved it since (#2957).
			if (parsed.note == 0)
				throw std::invalid_argument("a controller's quantizeOrigin needs a note");
			controller.quantizeOrigin = parsed;
		}
		controller.muted = json.value("muted", false);
		if (canCurve(type))
		{
			controller.curve =
				controllerCurveFromName(json.value("curve", std::string("step"))).value_or(ControllerCurve::Step);
			controller.bend = std::clamp(json.value("bend", 0.0), -1.0, 1.0);
		}
		if (hasNumber(type) || type == ControllerType::Smf)
			controller.number = json.value("number", uint16_t{0});
		if (hasChannel(type))
			controller.channel = json.value("channel", uint8_t{0});
		if (type == ControllerType::Articulation)
		{
			controller.articulation = json.value("articulation", std::string());
			controller.value = json.value("reset", false) ? 1 : 0;
		}
		else if (type == ControllerType::Program)
		{
			controller.value = json.value("bank", g_noBank);
		}
		else if (type == ControllerType::Dynamics)
		{
			const std::string symbol = json.value("dynamics", std::string());
			const std::optional<uint16_t> number = midi::dynamicsFromName(symbol);
			if (!number.has_value())
				throw std::invalid_argument("no dynamics symbol " + symbol);
			controller.number = *number;
		}
		else if (type == ControllerType::Text || type == ControllerType::Lyrics)
		{
			const std::string text = json.value("text", std::string());
			controller.data.assign(text.begin(), text.end());
		}
		else if (hasChannel(type) && json.contains("value"))
		{
			controller.value =
				static_cast<uint32_t>(std::llround(json.at("value").get<double>() * g_maxControllerValue));
		}
		if (type == ControllerType::SysEx)
			controller.data = json.at("data").get<std::vector<uint8_t>>();
		if (type == ControllerType::Smf)
			controller.data = json.value("data", std::vector<uint8_t>());
		return controller;
	}

	Json toJson(const MidiPart& part)
	{
		Json json = {{"id", part.id}, {"track", part.track}, {"name", part.name}, {"position", part.position.value},
			{"length", part.length}, {"mute", part.mute}, {"lock", part.lock}, {"shared", part.shared},
			{"group", part.group}, {"color", colorJson(part.color)}, {"lane", part.lane}, {"transpose", part.transpose},
			{"velocity", part.velocity}, {"rootKey", rootKeyName(part.rootKey)},
			{"globalTranspose", part.independent ? "independent" : "follow"}, {"pattern", part.pattern},
			{"patternOffset", part.patternOffset}, {"notes", toJsonArray(part.notes)},
			{"controllers", toJsonArray(part.controllers)}};
		if (part.fromHitpoints)
			json["fromHitpoints"] = true;
		if (part.fromPitchSegments)
			json["fromPitchSegments"] = true;
		if (!part.hiddenNotes.empty())
			json["hiddenNotes"] = toJsonArray(part.hiddenNotes);
		if (!part.hiddenControllers.empty())
			json["hiddenControllers"] = toJsonArray(part.hiddenControllers);
		return json;
	}

	Json toJson(const Marker& marker)
	{
		return {{"id", marker.id}, {"track", marker.track}, {"type", markerTypeName(marker.type)},
			{"number", marker.number}, {"position", marker.position.value},
			{"end", marker.type == MarkerType::Cycle ? Json(marker.end.value) : Json(nullptr)}, {"name", marker.name},
			{"color", colorJson(marker.color)}};
	}

	Json toJson(const VideoEvent& event)
	{
		return {{"id", event.id}, {"track", event.track}, {"position", event.position.value}, {"end", event.end.value},
			{"media", event.media}, {"offset", event.offset}, {"lock", event.lock}};
	}

	Json arrangerJson(const Project& project)
	{
		const auto track = std::find_if(project.trackById.begin(), project.trackById.end(),
			[](const auto& entry) { return entry.second.type == TrackType::Arranger; });
		std::vector<const ArrangerEvent*> order;
		order.reserve(project.arranger.events.size());
		for (const ArrangerEvent& event : project.arranger.events)
			order.push_back(&event);
		const auto start = [&project](const time::Position& position)
		{ return time::toSamples(position, project.tempo, project.sampleRate); };
		std::stable_sort(order.begin(), order.end(), [&start](const ArrangerEvent* a, const ArrangerEvent* b)
			{ return start(a->position) < start(b->position); });
		Json events = Json::array();
		for (const ArrangerEvent* event : order)
			events.push_back({{"id", event->id}, {"name", event->name}, {"position", event->position.value},
				{"end", event->end.value}, {"start", start(event->position)}, {"endSamples", start(event->end)}});
		Json chains = Json::array();
		for (const ArrangerChain& chain : project.arranger.chains)
		{
			Json steps = Json::array();
			for (const ArrangerStep& step : chain.steps)
				steps.push_back({{"event", step.event}, {"repeats", step.repeats},
					{"mode", g_arrangerRepeatModes.at(static_cast<size_t>(step.mode))}});
			chains.push_back({{"id", chain.id}, {"name", chain.name}, {"steps", steps}});
		}
		const ArrangerChain* active = activeArrangerChain(project);
		return {{"track", track == project.trackById.end() ? ObjectId{0} : track->first}, {"events", events},
			{"chains", chains}, {"chain", active == nullptr ? ObjectId{0} : active->id}, {"mode", project.arrangerMode},
			{"jumpMode", g_arrangerJumpModes.at(static_cast<size_t>(project.arrangerJump))}};
	}

	Json transposeJson(const Project& project)
	{
		const auto track = std::find_if(project.trackById.begin(), project.trackById.end(),
			[](const auto& entry) { return entry.second.type == TrackType::Transpose; });
		Json events = Json::array();
		for (const TransposeEvent& event : project.transpose.events)
			events.push_back({{"id", event.id}, {"position", event.position.value},
				{"start", time::toSamples(event.position, project.tempo, project.sampleRate)}, {"value", event.value}});
		const TransposeTrack& transpose = project.transpose;
		return {{"track", track == project.trackById.end() ? ObjectId{0} : track->first}, {"events", events},
			{"mute", transpose.mute}, {"keepInOctave", transpose.keepInOctave}, {"lock", transpose.lock}};
	}

	Json toJson(const LinkGroup& group)
	{
		return {{"id", group.id}, {"name", group.name}, {"channels", group.channels}, {"volume", group.volume},
			{"pan", group.pan}, {"mute", group.mute}, {"record", group.record}, {"eq", group.eq},
			{"dynamics", group.dynamics}, {"sends", group.sends}, {"inserts", group.inserts},
			{"automation", group.automation}, {"routing", group.routing}, {"selection", group.selection},
			{"vca", group.vca}};
	}

	LinkGroup linkGroupFromJson(const Json& json, const LinkGroup& fallback)
	{
		LinkGroup group = fallback;
		group.id = json.value("id", group.id);
		group.name = json.value("name", group.name);
		group.channels = json.value("channels", group.channels);
		group.volume = json.value("volume", group.volume);
		group.pan = json.value("pan", group.pan);
		group.mute = json.value("mute", group.mute);
		group.record = json.value("record", group.record);
		group.eq = json.value("eq", group.eq);
		group.dynamics = json.value("dynamics", group.dynamics);
		group.sends = json.value("sends", group.sends);
		group.inserts = json.value("inserts", group.inserts);
		group.automation = json.value("automation", group.automation);
		group.routing = json.value("routing", group.routing);
		group.selection = json.value("selection", group.selection);
		group.vca = json.value("vca", group.vca);
		return group;
	}

	Json toJson(const DrumMap& map)
	{
		Json sounds = Json::array();
		for (size_t pitch = 0; pitch < map.sounds.size(); ++pitch)
		{
			const DrumSound& sound = map.sounds[pitch];
			sounds.push_back({{"pitch", pitch}, {"name", sound.name}, {"snap", midi::toString(sound.snap)},
				{"mute", sound.mute}, {"iNote", sound.iNote}, {"oNote", sound.oNote},
				{"channel", sound.channel < 0 ? Json(nullptr) : Json(sound.channel)}, {"output", sound.output},
				{"displayNote", sound.score.displayNote}, {"notehead", sound.score.notehead},
				{"voice", sound.score.voice}, {"instrumentType", sound.score.instrumentType},
				{"technique", sound.score.technique}});
		}
		return {{"id", map.id}, {"name", map.name}, {"sounds", sounds}, {"order", map.order}};
	}

	DrumSound drumSoundFromJson(const Json& json, DrumSound sound)
	{
		const auto check = [](bool condition, const std::string& message)
		{
			if (!condition)
				throw std::invalid_argument(message);
		};
		sound.name = json.value("name", sound.name);
		if (json.contains("snap"))
		{
			const std::optional<midi::NoteValue> snap = midi::noteValueFromString(json.at("snap").get<std::string>());
			check(snap.has_value(), "snap must be a note value such as 1/16, 1/8T or 1/4.");
			sound.snap = snap.value_or(sound.snap);
		}
		sound.mute = json.value("mute", sound.mute);
		for (const auto& [key, note] : {std::pair<const char*, uint8_t*>{"iNote", &sound.iNote},
				 {"oNote", &sound.oNote}, {"displayNote", &sound.score.displayNote}})
			if (json.contains(key))
			{
				const auto value = json.at(key).get<int64_t>();
				check(value >= 0 && value <= 127, std::string(key) + " must be 0 to 127");
				*note = static_cast<uint8_t>(value);
			}
		if (json.contains("channel"))
		{
			const Json& channel = json.at("channel");
			sound.channel = channel.is_null() ? -1 : channel.get<int>();
			check(sound.channel >= -1 && sound.channel <= 15, "channel must be 0 to 15, or null or -1 for Any");
		}
		sound.output = json.value("output", sound.output);
		const auto choose = [&json, &check](const char* key, const auto& names, std::string& value)
		{
			if (!json.contains(key))
				return;
			value = json.at(key).get<std::string>();
			check(std::find(names.begin(), names.end(), value) != names.end(), std::string(key) + " can't be " + value);
		};
		choose("notehead", midi::g_drumNoteheads, sound.score.notehead);
		choose("voice", midi::g_drumVoices, sound.score.voice);
		choose("instrumentType", midi::g_drumInstrumentTypes, sound.score.instrumentType);
		choose("technique", midi::g_drumTechniques, sound.score.technique);
		return sound;
	}

	DrumMap drumMapFromJson(const Json& json, DrumMap map)
	{
		map.id = json.value("id", map.id);
		map.name = json.value("name", map.name);
		const Json sounds = json.value("sounds", Json::array());
		for (size_t i = 0; i < sounds.size(); ++i)
		{
			const auto pitch = sounds[i].at("pitch").get<int64_t>();
			if (pitch < 0 || pitch >= g_drumSounds)
				throw std::invalid_argument("sounds[" + std::to_string(i) + "].pitch must be 0 to 127");
			try
			{
				map.sounds.at(static_cast<size_t>(pitch)) =
					drumSoundFromJson(sounds[i], map.sounds.at(static_cast<size_t>(pitch)));
			}
			catch (const std::invalid_argument& error)
			{
				throw std::invalid_argument("sounds[" + std::to_string(i) + "]." + error.what());
			}
		}
		if (json.contains("order"))
		{
			const auto order = json.at("order").get<std::vector<int>>();
			std::array<bool, g_drumSounds> seen{};
			bool valid = order.size() == g_drumSounds;
			for (size_t i = 0; valid && i < order.size(); ++i)
			{
				valid = order[i] >= 0 && order[i] < g_drumSounds && !seen.at(static_cast<size_t>(order[i]));
				if (valid)
				{
					seen.at(static_cast<size_t>(order[i])) = true;
					map.order.at(i) = static_cast<uint8_t>(order[i]);
				}
			}
			if (!valid)
				throw std::invalid_argument("order must have each pitch 0 to 127 once");
		}
		return map;
	}

	namespace
	{
		// A quick control's target from a file (Track::quickControls, #195): an entry that isn't an object, or whose
		// type this build doesn't know, e.g. from a newer one, leaves the slot empty.
		std::optional<AutomationTarget> quickControlTargetFromJson(const Json& json)
		{
			if (!json.is_object())
				return std::nullopt;
			const std::optional<AutomationTargetType> type =
				automationTargetTypeFromName(json.value("type", std::string()));
			if (!type.has_value())
				return std::nullopt;
			AutomationTarget target;
			target.type = *type;
			if (json.contains("parameter") && json.at("parameter").is_number_unsigned())
				target.parameter = json.at("parameter").get<uint32_t>();
			if (json.contains("number") && json.at("number").is_number_integer())
				target.number = static_cast<uint8_t>(std::clamp<int64_t>(json.at("number").get<int64_t>(), 0, 127));
			if (json.contains("channel") && json.at("channel").is_number_integer())
				target.channel = static_cast<uint8_t>(std::clamp<int64_t>(json.at("channel").get<int64_t>(), 0, 15));
			if (json.contains("slot") && json.at("slot").is_number_unsigned())
				target.slot = json.at("slot").get<ObjectId>();
			return target;
		}
	}

	Json toJson(const AutomationTarget& target)
	{
		Json json = {{"type", automationTargetTypeName(target.type)}};
		switch (target.type)
		{
		case AutomationTargetType::Volume:
		case AutomationTargetType::Pan:
		case AutomationTargetType::PanLeft:
		case AutomationTargetType::PanRight:
		case AutomationTargetType::Mute:
			break;
		case AutomationTargetType::Instrument:
		case AutomationTargetType::Strip:
			json["parameter"] = target.parameter;
			break;
		case AutomationTargetType::Plugin:
			json["slot"] = target.slot;
			json["parameter"] = target.parameter;
			break;
		case AutomationTargetType::Controller:
		case AutomationTargetType::PolyPressure:
			json["number"] = target.number;
			json["channel"] = target.channel;
			break;
		case AutomationTargetType::PitchBend:
		case AutomationTargetType::ChannelPressure:
			json["channel"] = target.channel;
			break;
		case AutomationTargetType::MidiEffect:
			json["number"] = target.number;
			json["parameter"] = target.parameter;
			break;
		case AutomationTargetType::SendOn:
		case AutomationTargetType::SendPreFader:
		case AutomationTargetType::SendLevel:
		case AutomationTargetType::DirectRoute:
			json["number"] = target.number;
			break;
		}
		return json;
	}

	Json toJson(const AutomationPoint& point)
	{
		Json json = {{"id", point.id}, {"position", point.position.value}, {"value", point.value},
			{"shape", automationShapeName(point.shape)}};
		if (point.shape == AutomationShape::Curve)
			json["curve"] = point.curve;
		if (point.terminator)
			json["terminator"] = true;
		return json;
	}

	Json toJson(const AutomationLane& lane)
	{
		const auto sortedJson = [](const std::map<ObjectId, AutomationPoint>& map)
		{
			std::vector<const AutomationPoint*> points;
			points.reserve(map.size());
			for (const auto& [id, point] : map)
				points.push_back(&point);
			std::stable_sort(points.begin(), points.end(), [](const AutomationPoint* a, const AutomationPoint* b)
				{ return a->position.value < b->position.value; });
			Json list = Json::array();
			for (const AutomationPoint* point : points)
				list.push_back(toJson(*point));
			return list;
		};
		Json json = {{"id", lane.id}, {"track", lane.track}, {"target", toJson(lane.target)}, {"read", lane.read},
			{"write", lane.write}, {"suspendRead", lane.suspendRead}, {"suspendWrite", lane.suspendWrite},
			{"points", sortedJson(lane.points)}, {"trim", sortedJson(lane.trim)}};
		if (lane.bus != 0) // a bus's lane has track 0 (#2339)
			json["bus"] = lane.bus;
		return json;
	}

	Json toJson(const std::vector<ProjectColor>& colors)
	{
		Json json = Json::array();
		for (const ProjectColor& color : colors)
			json.push_back({{"name", color.name}, {"color", color.color}});
		return json;
	}

	std::vector<ProjectColor> colorsFromJson(const Json& json)
	{
		std::vector<ProjectColor> colors;
		for (const Json& item : json)
		{
			ProjectColor color{item.at("name").get<std::string>(), item.at("color").get<std::string>()};
			if (!isColor(color.color))
				throw std::invalid_argument("color " + color.color + " isn't #rrggbb");
			colors.push_back(std::move(color));
		}
		if (colors.empty())
			throw std::invalid_argument("a color set has at least one color");
		return colors;
	}

	Json toJson(const MixerView& view)
	{
		return {{"hidden", view.hidden}, {"hiddenTypes", view.hiddenTypes}, {"channelWidth", view.channelWidth},
			{"sectionHeight", view.sectionHeight}, {"channelCount", view.channelCount}, {"lockedLeft", view.lockedLeft},
			{"lockedRight", view.lockedRight}, {"linked", view.linked}};
	}

	Json toJson(const TrackVisibility& visibility)
	{
		Json configurations = Json::array();
		for (const VisibilityConfiguration& configuration : visibility.configurations)
			configurations.push_back({{"name", configuration.name}, {"hidden", configuration.hidden}});
		return {{"hidden", visibility.hidden}, {"sync", visibility.sync}, {"configurations", configurations},
			{"configuration", visibility.configuration}, {"hiddenTypes", visibility.hiddenTypes}};
	}

	TrackVisibility trackVisibilityFromJson(const Json& json)
	{
		TrackVisibility visibility;
		const auto ids = [](const Json& object, const char* key)
		{
			std::vector<ObjectId> ids;
			if (const auto found = object.find(key); found != object.end() && found->is_array())
				for (const Json& id : *found)
					if (id.is_number_unsigned())
						ids.push_back(id.get<ObjectId>());
			return ids;
		};
		visibility.hidden = ids(json, "hidden");
		if (const auto sync = json.find("sync"); sync != json.end() && sync->is_string())
			visibility.sync = sync->get<std::string>();
		if (const auto configurations = json.find("configurations");
			configurations != json.end() && configurations->is_array())
			for (const Json& item : *configurations)
			{
				VisibilityConfiguration configuration;
				if (const auto name = item.find("name"); name != item.end() && name->is_string())
					configuration.name = name->get<std::string>();
				configuration.hidden = ids(item, "hidden");
				visibility.configurations.push_back(std::move(configuration));
			}
		if (const auto configuration = json.find("configuration");
			configuration != json.end() && configuration->is_string())
			visibility.configuration = configuration->get<std::string>();
		if (const auto types = json.find("hiddenTypes"); types != json.end() && types->is_array())
			for (const Json& type : *types)
				if (type.is_string())
					visibility.hiddenTypes.push_back(type.get<std::string>());
		return visibility;
	}

	Json toJson(const TrackLayout& layout, const Project& project)
	{
		Json heights = Json::array();
		for (const auto& [track, height] : layout.heights)
			heights.push_back({{"track", track}, {"height", height}});
		Json json = {{"heights", std::move(heights)}, {"folded", layout.folded}};
		for (const auto& [id, lanes] : layout.laneHeights)
			if (const auto track = project.trackById.find(id); track != project.trackById.end())
			{
				std::map<int, double> byLane;
				const std::vector<int>& order = track->second.laneOrder;
				for (const auto& [key, height] : lanes)
				{
					const auto at = std::find(order.begin(), order.end(), key);
					byLane[at == order.end() ? key : static_cast<int>(at - order.begin())] = height;
				}
				for (const auto& [lane, height] : byLane)
					json["laneHeights"].push_back({{"track", id}, {"lane", lane}, {"height", height}});
			}
		return json;
	}

	TrackLayout trackLayoutFromJson(const Json& json)
	{
		TrackLayout layout;
		if (const auto heights = json.find("heights"); heights != json.end() && heights->is_array())
			for (const Json& item : *heights)
				if (item.is_object() && item.value("track", Json()).is_number_unsigned() &&
					item.value("height", Json()).is_number() && std::isfinite(item.at("height").get<double>()))
					layout.heights[item.at("track").get<ObjectId>()] =
						std::clamp(item.at("height").get<double>(), g_minTrackHeight, g_maxTrackHeight);
		if (const auto heights = json.find("laneHeights"); heights != json.end() && heights->is_array())
			for (const Json& item : *heights)
				if (item.is_object() && item.value("track", Json()).is_number_unsigned() &&
					item.value("lane", Json()).is_number_integer() && item.at("lane").get<int64_t>() >= 0 &&
					item.at("lane").get<int64_t>() <= g_lastLane && item.value("height", Json()).is_number() &&
					std::isfinite(item.at("height").get<double>()))
					layout.laneHeights[item.at("track").get<ObjectId>()][item.at("lane").get<int>()] =
						std::clamp(item.at("height").get<double>(), g_minTrackHeight, g_maxTrackHeight);
		if (const auto folded = json.find("folded"); folded != json.end() && folded->is_array())
			for (const Json& id : *folded)
				if (id.is_number_unsigned())
					layout.folded.push_back(id.get<ObjectId>());
		std::sort(layout.folded.begin(), layout.folded.end());
		layout.folded.erase(std::unique(layout.folded.begin(), layout.folded.end()), layout.folded.end());
		return layout;
	}

	Json toJson(const ProjectWorkspaces& workspaces)
	{
		Json list = Json::array();
		for (const Workspace& workspace : workspaces.workspaces)
		{
			const Json layout = Json::parse(workspace.layout, nullptr, false);
			list.push_back({{"name", workspace.name}, {"layout", layout.is_object() ? layout : Json::object()}});
		}
		return {{"workspaces", list}, {"active", {{"type", workspaces.activeType}, {"name", workspaces.active}}}};
	}

	ProjectWorkspaces workspacesFromJson(const Json& json)
	{
		ProjectWorkspaces workspaces;
		if (!json.is_object())
			return workspaces;
		for (const Json& workspace : json.value("workspaces", Json::array()))
		{
			if (!workspace.is_object())
				continue;
			const auto name = workspace.value("name", std::string());
			const Json layout = workspace.value("layout", Json());
			const bool taken = std::any_of(workspaces.workspaces.begin(), workspaces.workspaces.end(),
				[&name](const Workspace& other) { return other.name == name; });
			if (!name.empty() && layout.is_object() && !taken)
				workspaces.workspaces.push_back({name, layout.dump()});
		}
		const Json active = json.value("active", Json::object());
		const auto type = active.is_object() ? active.value("type", std::string()) : std::string();
		if (type == "global" || type == "project")
		{
			workspaces.activeType = type;
			workspaces.active = active.value("name", std::string());
		}
		return workspaces;
	}

	namespace
	{
		Json mixersJson(const std::map<std::string, MixerView>& mixers)
		{
			Json json = Json::object();
			for (const auto& [name, view] : mixers)
				json[name] = toJson(view);
			return json;
		}

		// Each snapshot's channels as their id, fader, pan, strip sections, sends and inserts (#542).
		Json mixerSnapshotsJson(const std::vector<MixerSnapshot>& snapshots)
		{
			Json json = Json::array();
			for (const MixerSnapshot& snapshot : snapshots)
			{
				Json channels = Json::array();
				for (const SnapshotChannel& saved : snapshot.channels)
				{
					Json sends = Json::array();
					for (const Send& send : saved.sends)
						sends.push_back(toJson(send));
					Json slots = Json::array();
					for (const Slot& slot : saved.slots)
						slots.push_back(toJson(slot));
					Json channel = {{"id", saved.id}, {"volume", saved.volume}, {"pan", saved.pan},
						{"panner", saved.panner == StereoPanner::Combined ? "combined" : "balance"},
						{"panLeft", saved.panLeft}, {"panRight", saved.panRight}, {"panBypass", saved.panBypass},
						{"channelPanner", channelPannerName(saved.channelPanner)}, {"sends", std::move(sends)},
						{"slots", std::move(slots)}, {"preFaderSlots", saved.preFaderSlots}};
					channel.update(toJson(saved.sections));
					channels.push_back(std::move(channel));
				}
				json.push_back({{"name", snapshot.name}, {"notes", snapshot.notes}, {"channels", std::move(channels)}});
			}
			return json;
		}
	}

	Json toJson(const time::TempoMap& tempo)
	{
		Json points = Json::array();
		for (const time::TempoPoint& point : tempo.points())
			points.push_back({{"position", point.position}, {"bpm", point.bpm}, {"ramp", point.ramp}});
		return points;
	}

	time::TempoMap tempoFromJson(const Json& points)
	{
		std::vector<time::TempoPoint> tempo;
		for (const Json& point : points)
			tempo.push_back(
				{point.at("position").get<time::Ticks>(), point.at("bpm").get<double>(), point.at("ramp").get<bool>()});
		return time::TempoMap(tempo);
	}

	Json toJson(const TransportState& state)
	{
		return {{"cursor", state.cursor}, {"left", state.left}, {"right", state.right}, {"cycle", state.cycle},
			{"lockPunchToLocators", state.lockPunchToLocators}, {"punchInPosition", state.punchInPosition},
			{"punchOutPosition", state.punchOutPosition}, {"punchIn", state.punchIn}, {"punchOut", state.punchOut},
			{"preRoll", state.preRoll}, {"preRollSeconds", state.preRollSeconds}, {"postRoll", state.postRoll},
			{"postRollSeconds", state.postRollSeconds}};
	}

	TransportState transportStateFrom(const Json& json)
	{
		// The transport clamps the positions and amounts to what it takes.
		TransportState state;
		state.cursor = json.value("cursor", state.cursor);
		state.left = json.value("left", state.left);
		state.right = json.value("right", state.right);
		state.cycle = json.value("cycle", state.cycle);
		state.lockPunchToLocators = json.value("lockPunchToLocators", state.lockPunchToLocators);
		state.punchInPosition = json.value("punchInPosition", state.punchInPosition);
		state.punchOutPosition = json.value("punchOutPosition", state.punchOutPosition);
		state.punchIn = json.value("punchIn", state.punchIn);
		state.punchOut = json.value("punchOut", state.punchOut);
		state.preRoll = json.value("preRoll", state.preRoll);
		state.preRollSeconds = json.value("preRollSeconds", state.preRollSeconds);
		state.postRoll = json.value("postRoll", state.postRoll);
		state.postRollSeconds = json.value("postRollSeconds", state.postRollSeconds);
		return state;
	}

	Json toJson(const Project& project)
	{
		Json busses = Json::array();
		for (const Bus& bus : project.busses)
			busses.push_back(toJson(bus));
		Json cueMixes = Json::array();
		for (const CueMix& cue : project.cueMixes)
			cueMixes.push_back(toJson(cue));
		Json tracks = Json::array();
		for (const ObjectId id : project.trackOrder())
			tracks.push_back(toJson(project.trackById.at(id)));
		Json signatures = Json::array();
		for (const time::SignatureChange& change : project.signatures.changes())
		{
			signatures.push_back({{"bar", change.bar}, {"numerator", change.signature.numerator},
				{"denominator", change.signature.denominator}});
			if (!change.clickPattern.empty())
				signatures.back()["clickPattern"] = change.clickPattern;
		}
		Json json = {{"name", project.name}, {"sampleRate", project.sampleRate}, {"tempo", toJson(project.tempo)},
			{"tempoTrackActive", project.tempoTrackActive}, {"tempoTrack", toJson(project.tempoTrack())},
			{"fixedTempo", project.fixedTempo()}, {"tempoLimits", tempoLimitsJson(project)}, {"signatures", signatures},
			{"autoFades", toJson(project.autoFades)}, {"panLaw", panLawName(project.panLaw)},
			{"maxVolume", project.maxVolume}, {"colors", toJson(project.colors)}, {"busses", busses},
			{"cueMixes", cueMixes}, {"tracks", tracks}, {"channels", toJsonArray(project.channels)},
			{"slots", toJsonArray(project.slots)}, {"media", toJsonArray(project.media)}, {"clips", clipsJson(project)},
			{"poolFolders", toJsonArray(project.poolFolders)}, {"audioEvents", toJsonArray(project.audioEvents)},
			{"audioParts", toJsonArray(project.audioParts)}, {"midiParts", toJsonArray(project.midiParts)},
			{"markers", toJsonArray(project.markers)}, {"videoEvents", toJsonArray(project.videoEvents)},
			{"automation", toJsonArray(project.automation)}, {"linkGroups", toJsonArray(project.linkGroups)},
			{"arranger", arrangerJson(project)}, {"rootKey", rootKeyName(project.rootKey)},
			{"transpose", transposeJson(project)}, {"chords", chordJson(project)},
			{"chordPads", chordPadsJson(project)}, {"drumMaps", toJsonArray(project.drumMaps)},
			{"articulationMaps", toJsonArray(project.articulationMaps)}, {"patterns", toJsonArray(project.patterns)},
			{"layered", layeredJson(project)}, {"modulators", modulatorsJson(project)},
			{"inputTransformer", midi::toJson(project.inputTransformer)}, {"virginTerritory", project.virginTerritory},
			{"adm", toJson(project.adm)}, {"automationSettings", toJson(project.automationSettings)},
			{"ccAutomation", toJson(project.ccAutomation)}, {"quantize", midi::toJson(project.quantize)},
			{"autoQuantize", project.autoQuantize}, {"quantizePreset", project.quantizePreset},
			{"activeMarkerTrack", project.activeMarkerTrack}, {"snap", toJson(project.snap)},
			{"nudge", toJson(project.nudge)}, {"mixers", mixersJson(project.mixers)},
			{"mixerSnapshots", mixerSnapshotsJson(project.mixerSnapshots)},
			{"trackVisibility", toJson(project.trackVisibility)}, {"trackLayout", toJson(project.trackLayout, project)},
			{"metronome", metronome::toJson(project.metronome)}, {"workspaces", toJson(project.workspaces)},
			{"exportQueue", exportQueueJson(project.exportQueue)}};
		json.update(toJson(project.setup));
		if (!project.lastExport.empty())
			json["lastExport"] = Json::parse(project.lastExport);
		if (project.previewStart)
			json["previewStart"] = *project.previewStart;
		if (!project.presetKeeps.empty())
			json["presetKeeps"] = project.presetKeeps;
		// What the inactive track versions hold (#165).
		Json versionContents = Json::array();
		for (const ObjectId id : project.trackOrder())
			for (const TrackVersion& version : project.trackById.at(id).versions)
				if (version.id != project.trackById.at(id).activeVersion)
				{
					Json events = Json::array();
					for (const AudioEvent& event : version.audioEvents)
						events.push_back(toJson(event));
					Json audioParts = Json::array();
					for (const AudioPart& part : version.audioParts)
						audioParts.push_back(toJson(part));
					Json midiParts = Json::array();
					for (const MidiPart& part : version.midiParts)
						midiParts.push_back(toJson(part));
					versionContents.push_back({{"track", id}, {"version", version.id}, {"audioEvents", events},
						{"audioParts", audioParts}, {"midiParts", midiParts}});
				}
		json["versionContents"] = std::move(versionContents);
		return json;
	}

	namespace
	{
		bool numberTaken(const Project& project, const Marker& marker, int number)
		{
			return std::any_of(project.markers.begin(), project.markers.end(),
				[&marker, number](const auto& entry)
				{
					const Marker& other = entry.second;
					return other.id != marker.id && other.track == marker.track && other.type == marker.type &&
						other.number == number;
				});
		}

		// Markers without a track go onto a new marker track at the top, which becomes the active one if none is.
		// Markers without a number get the first free ones on their track, in timeline order. Cycle markers shorter
		// than a sample get longer.
		void placeOldMarkers(Project& project)
		{
			const bool trackless = std::any_of(project.markers.begin(), project.markers.end(),
				[](const auto& entry) { return entry.second.track == 0; });
			if (trackless)
			{
				Track track;
				track.id = project.newId();
				track.type = TrackType::Marker;
				track.name = "Markers";
				project.trackById[track.id] = track;
				project.tracks.insert(project.tracks.begin(), track.id);
				if (project.activeMarkerTrack == 0)
					project.activeMarkerTrack = track.id;
				for (auto& [id, marker] : project.markers)
					if (marker.track == 0)
						marker.track = track.id;
			}
			std::vector<Marker*> unnumbered;
			for (auto& [id, marker] : project.markers)
			{
				keepMinimumLength(project, marker);
				if (marker.number == 0)
					unnumbered.push_back(&marker);
			}
			std::stable_sort(unnumbered.begin(), unnumbered.end(),
				[](const Marker* a, const Marker* b) { return a->position.value < b->position.value; });
			for (Marker* marker : unnumbered)
			{
				int number = 1;
				while (numberTaken(project, *marker, number))
					++number;
				marker->number = number;
			}
		}

		std::string numberText(double value)
		{
			std::ostringstream text;
			text << value;
			return text.str();
		}

		// A number from a file: finite and from minimum to maximum.
		double checkedNumber(const Json& value, double minimum, double maximum, const std::string& name)
		{
			const auto number = value.get<double>();
			if (!std::isfinite(number) || number < minimum || number > maximum)
				throw std::invalid_argument(
					name + " must be a number from " + numberText(minimum) + " to " + numberText(maximum));
			return number;
		}

		// A level in dB: one beyond the faders' range, as files from before #2956 have above a maximum volume that
		// was lowered, comes to its end with a warning, so that the project keeps everything else.
		double levelFromJson(
			const Json& value, double maxVolume, const std::string& name, std::vector<std::string>* warnings)
		{
			const double level =
				checkedNumber(value, std::numeric_limits<double>::lowest(), std::numeric_limits<double>::max(), name);
			const double limited = std::clamp(level, g_minChannelVolume, maxVolume);
			if (limited != level && warnings != nullptr)
				warnings->push_back(name + " was set from " + numberText(level) + " to " + numberText(limited) +
					" dB, the faders' limit");
			return limited;
		}

		// A bus's or channel's format; files from before formats have only a channel count.
		ChannelFormat formatFromJson(const Json& json)
		{
			if (json.contains("format"))
			{
				const std::string name = json.at("format").get<std::string>();
				if (const std::optional<ChannelFormat> format = formatFromName(name))
					return *format;
				throw std::invalid_argument("unknown format " + name);
			}
			const int channels = json.at("channels").get<int>();
			const ChannelFormat format = defaultFormat(channels);
			if (format == ChannelFormat::None && channels != 0)
				throw std::invalid_argument("no format has " + std::to_string(channels) + " channels");
			return format;
		}

		// The values of a channel's instrument parameters from a file. Like parameter.set, values beyond a parameter's
		// range stop at its ends and stepped ones round, since a newer build may have widened the range; values of
		// parameters the instrument doesn't have, e.g. from a newer build, are left out. A hosted plugin instrument's
		// values are kept as they are, as a plugin slot's are, since this build may not know the plugin.
		std::map<uint32_t, double> instrumentParametersFromJson(
			const Json& json, const std::string& instrument, const std::string& name)
		{
			if (!json.is_array())
				throw std::invalid_argument(name + " instrumentParameters must be a list");
			std::map<uint32_t, double> values;
			const processors::BuiltinInfo* info = processors::findBuiltin(instrument);
			const bool plugin = info == nullptr && isPluginId(instrument);
			for (const Json& item : json)
			{
				if (!item.is_object() || !item.contains("parameter") || !isParameterId(item.at("parameter")) ||
					!item.contains("value") || !item.at("value").is_number())
					throw std::invalid_argument(name + " has an instrument parameter that isn't one: " + item.dump());
				const auto id = item.at("parameter").get<uint32_t>();
				const processors::ParameterInfo* parameter =
					info != nullptr ? processors::findParameter(*info, id) : nullptr;
				if (parameter == nullptr && !plugin)
					continue;
				const std::string valueName = name + " parameter " + std::to_string(id);
				double value = item.at("value").get<double>();
				if (!std::isfinite(value))
					throw std::invalid_argument(valueName + " must be a finite number");
				if (parameter != nullptr)
				{
					value = std::clamp(value, parameter->minimum, parameter->maximum);
					if (parameter->stepped)
						value = std::round(value);
				}
				if (!values.emplace(id, value).second)
					throw std::invalid_argument(valueName + " is there twice");
			}
			return values;
		}

		// A hosted plugin instrument's state from a file (#73), base64 like a slot's; a built-in instrument has none.
		std::shared_ptr<const std::vector<uint8_t>> instrumentStateFromJson(
			const Json& json, const std::string& instrument, const std::string& name, const char* field)
		{
			if (!isPluginId(instrument) || processors::findBuiltin(instrument) != nullptr)
				return nullptr;
			const auto stored = json.find(field);
			if (stored == json.end() || stored->is_null())
				return nullptr;
			if (!stored->is_string())
				throw std::invalid_argument(name + " " + field + " must be base64 text");
			std::optional<std::vector<uint8_t>> state = fromBase64(stored->get<std::string>());
			if (!state.has_value())
				throw std::invalid_argument(name + " " + field + " isn't base64");
			return std::make_shared<const std::vector<uint8_t>>(std::move(*state));
		}

		// The values of a slot's parameters from a file. A built-in plugin's are checked like instrument parameters;
		// the values of other plugins, which this build may not have, are kept as long as they are numbers.
		std::map<uint32_t, double> slotParametersFromJson(const Json& json, const Slot& slot, const std::string& name)
		{
			// A built-in plugin this build has: values as for an instrument. Others, e.g. one of a newer build, keep
			// theirs.
			if (const processors::BuiltinInfo* builtin = processors::findBuiltinPlugin(slot.plugin))
				return instrumentParametersFromJson(json, builtin->id, name);
			if (!json.is_array())
				throw std::invalid_argument(name + " parameters must be a list");
			std::map<uint32_t, double> values;
			for (const Json& item : json)
			{
				if (!item.is_object() || !item.contains("parameter") || !isParameterId(item.at("parameter")) ||
					!item.contains("value") || !item.at("value").is_number())
					throw std::invalid_argument(name + " has a parameter that isn't one: " + item.dump());
				const auto id = item.at("parameter").get<uint32_t>();
				const std::string valueName = name + " parameter " + std::to_string(id);
				const auto value = item.at("value").get<double>();
				if (!std::isfinite(value))
					throw std::invalid_argument(valueName + " must be a finite number");
				if (!values.emplace(id, value).second)
					throw std::invalid_argument(valueName + " is there twice");
			}
			return values;
		}

		std::vector<SideChainSource> sideChainFromJson(
			const Json& sideChain, const std::string& name, const char* field)
		{
			std::vector<SideChainSource> sources;
			if (!sideChain.is_array())
				throw std::invalid_argument(name + " has a " + field + " that isn't an array");
			if (sideChain.size() > g_maxSideChainSources)
				throw std::invalid_argument(
					name + " has more side-chain sources than " + std::to_string(g_maxSideChainSources));
			for (const Json& source : sideChain)
			{
				SideChainSource read;
				read.input = source.value("input", 0U);
				if (read.input >= g_maxSideChainInputs)
					throw std::invalid_argument(
						name + " has a side-chain input index of " + std::to_string(read.input));
				read.channel = source.at("channel").get<ObjectId>();
				read.level = source.value("level", 0.0);
				read.preFader = source.value("preFader", false);
				read.enabled = source.value("enabled", true);
				sources.push_back(read);
			}
			return sources;
		}

		Slot slotFromJson(const Json& item)
		{
			Slot slot;
			slot.id = item.at("id").get<ObjectId>();
			const std::string name = "slot " + std::to_string(slot.id);
			slot.channel = item.at("channel").get<ObjectId>();
			slot.plugin = item.at("plugin").get<std::string>();
			const size_t colon = slot.plugin.find(':');
			if (colon == std::string::npos || colon == 0 || colon + 1 == slot.plugin.size())
				throw std::invalid_argument(name + " has a plugin id that isn't \"<format>:<id>\": " + slot.plugin);
			slot.name = item.value("name", std::string());
			slot.bypass = item.value("bypass", false);
			slot.active = item.value("active", true);
			const processors::BuiltinInfo* builtin = processors::findBuiltinPlugin(slot.plugin);
			if (builtin != nullptr && builtin->instrument)
				throw std::invalid_argument(name + ": " + slot.plugin + " is an instrument, not an effect");
			slot.parameters = slotParametersFromJson(item.value("parameters", Json::array()), slot, name);
			if (item.contains("split"))
			{
				const Json& split = item.at("split");
				slot.splitLeft = split.value("left", ObjectId{0});
				slot.splitRight = split.value("right", ObjectId{0});
			}
			if (item.contains("sideChainEnabled"))
				slot.sideChainEnabled = item.at("sideChainEnabled").get<bool>();
			if (item.contains("sideChain"))
				slot.sideChain = sideChainFromJson(item.at("sideChain"), name, "sideChain");
			if (item.contains("state"))
			{
				std::optional<std::vector<uint8_t>> state = fromBase64(item.at("state").get<std::string>());
				if (!state.has_value())
					throw std::invalid_argument(name + " state isn't base64");
				slot.state = std::make_shared<const std::vector<uint8_t>>(std::move(*state));
			}
			if (item.contains("otherParameters"))
				slot.otherParameters = slotParametersFromJson(item.at("otherParameters"), slot, name + " other");
			if (item.contains("otherState"))
			{
				std::optional<std::vector<uint8_t>> state = fromBase64(item.at("otherState").get<std::string>());
				if (!state.has_value())
					throw std::invalid_argument(name + " otherState isn't base64");
				slot.otherState = std::make_shared<const std::vector<uint8_t>>(std::move(*state));
			}
			if (item.contains("otherValues"))
			{
				if (!item.at("otherValues").is_array())
					throw std::invalid_argument(name + " otherValues must be a list");
				for (const Json& value : item.at("otherValues"))
				{
					const uint32_t parameter = value.at("parameter").get<uint32_t>();
					const double number = value.at("value").get<double>();
					if (!std::isfinite(number))
						throw std::invalid_argument(name + " other value of parameter " + std::to_string(parameter) +
							" must be a finite number");
					if (!slot.otherValues
							.emplace(parameter, SlotParameterValue{number, value.value("fromPlugin", true)})
							.second)
						throw std::invalid_argument(
							name + " has other value of parameter " + std::to_string(parameter) + " twice");
				}
			}
			slot.settingsB = item.value("settingsB", false);
			if (!slot.otherParameters.has_value() && slot.otherState)
				slot.otherParameters = std::map<uint32_t, double>{};
			if (!slot.otherParameters.has_value())
			{
				slot.settingsB = false;
				slot.otherValues.clear();
			}
			return slot;
		}

		// An optional whole number from a file, 0 if it is missing.
		int64_t checkedInteger(const Json& json, const char* key, int64_t maximum, const std::string& name)
		{
			const auto value = json.value(key, int64_t{0});
			if (value < 0 || value > maximum)
				throw std::invalid_argument(name + "." + key + " must be from 0 to " + std::to_string(maximum));
			return value;
		}

		// The mixer snapshots from a file (#542), checked as the channels are; a snapshot may keep channels that are
		// gone.
		std::vector<MixerSnapshot> mixerSnapshotsFromJson(const Json& json)
		{
			if (json.size() > g_maxMixerSnapshots)
				throw std::invalid_argument(
					"there are more than " + std::to_string(g_maxMixerSnapshots) + " mixer snapshots");
			std::vector<MixerSnapshot> snapshots;
			for (const Json& item : json)
			{
				MixerSnapshot snapshot;
				snapshot.name = item.at("name").get<std::string>();
				snapshot.notes = item.value("notes", std::string());
				const std::string name = "mixer snapshot " + snapshot.name;
				for (const Json& entry : item.at("channels"))
				{
					SnapshotChannel saved;
					saved.id = entry.at("id").get<ObjectId>();
					saved.volume = checkedNumber(
						entry.value("volume", Json(0.0)), g_minChannelVolume, g_maxChannelVolume, name + " volume");
					saved.pan = checkedNumber(entry.value("pan", Json(0.0)), -1.0, 1.0, name + " pan");
					saved.panner =
						entry.value("panner", "balance") == "combined" ? StereoPanner::Combined : StereoPanner::Balance;
					saved.panLeft = checkedNumber(entry.value("panLeft", Json(-1.0)), -1.0, 1.0, name + " panLeft");
					saved.panRight = checkedNumber(entry.value("panRight", Json(1.0)), -1.0, 1.0, name + " panRight");
					saved.panBypass = entry.value("panBypass", false);
					saved.channelPanner = channelPannerFromName(entry.value("channelPanner", std::string("panner")))
											  .value_or(ChannelPanner::Panner);
					saved.sections = sectionsFromJson(entry);
					if (entry.contains("preFaderSlots"))
						saved.preFaderSlots = static_cast<size_t>(
							checkedInteger(entry, "preFaderSlots", static_cast<int64_t>(g_maxSlots), name));
					const Json sends = entry.value("sends", Json::array());
					for (size_t s = 0; s < std::min(sends.size(), g_maxSends); ++s)
					{
						saved.sends[s] = {sends[s].value("destination", ObjectId{0}), sends[s].value("on", false),
							checkedNumber(sends[s].value("level", Json(0.0)), g_minChannelVolume, g_maxChannelVolume,
								name + " send level"),
							sends[s].value("preFader", false)};
						readSendPanning(saved.sends[s], sends[s]);
						saved.sends[s].sideChainInput = sideChainInputFromJson(sends[s]);
					}
					linkSendPannersLikeTheFile(saved.sends, sends.size());
					for (const Json& slot : entry.value("slots", Json::array()))
						saved.slots.push_back(slotFromJson(slot));
					if (saved.slots.size() > g_maxSlots)
						throw std::invalid_argument(name + " has more than " + std::to_string(g_maxSlots) + " slots");
					snapshot.channels.push_back(std::move(saved));
				}
				snapshots.push_back(std::move(snapshot));
			}
			return snapshots;
		}

		// An automation lane from a file, checked as far as the automation commands check what they get without
		// the instrument (whose parameters may have changed): the track it fits, the target's numbers and its
		// points. NaN or a curve that overflows exp() would otherwise reach the audio. Levels beyond the faders' range
		// come to its end with a warning for the lane, as levelFromJson does it. None for a target its track lacks,
		// which older builds could write (#2954): the lane is left out with a warning.
		std::optional<AutomationLane> automationLaneFromJson(
			const Project& project, const Json& item, std::vector<std::string>* warnings)
		{
			AutomationLane lane;
			lane.id = item.at("id").get<ObjectId>();
			lane.track = item.at("track").get<ObjectId>();
			lane.bus = item.value("bus", ObjectId{0}); // a bus's lane has track 0 (#2339)
			lane.read = item.at("read").get<bool>();
			// Files from before the write modes (#122) have none of these.
			lane.write = item.value("write", false);
			lane.suspendRead = item.value("suspendRead", false);
			lane.suspendWrite = item.value("suspendWrite", false);
			const std::string name = "automation lane " + std::to_string(lane.id);
			const auto found = project.trackById.find(lane.track);
			const bool onBus = lane.track == 0 && lane.bus != 0;
			if (onBus)
			{
				const auto bus = std::find_if(project.busses.begin(), project.busses.end(),
					[&lane](const Bus& each) { return each.id == lane.bus; });
				if (bus == project.busses.end())
					throw std::invalid_argument(name + " is on no bus");
				if (const Json& type = item.at("target").at("type"); type != "volume" && type != "strip" &&
					type != "plugin" && !(type == "directRoute" && hasHardwareRouting(*bus)))
					throw std::invalid_argument(name +
						" is on a bus but its target isn't the bus's volume, a strip parameter, a plugin parameter or "
						"one of its direct routing switches");
			}
			else if (found == project.trackById.end() || project.channels.count(found->second.channel) == 0)
			{
				throw std::invalid_argument(name + " is on no track with a channel");
			}
			static const Track noTrack;
			const Track& track = onBus ? noTrack : found->second;

			const Json& target = item.at("target");
			const std::optional<AutomationTargetType> type =
				automationTargetTypeFromName(target.at("type").get<std::string>());
			if (!type.has_value())
				throw std::invalid_argument(name + " has an unknown target type " + target.at("type").dump());
			lane.target.type = *type;
			lane.target.parameter =
				static_cast<uint32_t>(checkedInteger(target, "parameter", UINT32_MAX, name + " target"));
			lane.target.number = static_cast<uint8_t>(checkedInteger(target, "number", 127, name + " target"));
			lane.target.channel = static_cast<uint8_t>(checkedInteger(target, "channel", 15, name + " target"));
			lane.target.slot = target.value("slot", ObjectId{0});
			const bool midi = track.type == TrackType::Midi || track.type == TrackType::Instrument;
			bool fits = midi;
			double minimum = 0.0;
			double maximum = 1.0;
			switch (lane.target.type)
			{
			case AutomationTargetType::SendOn:
			case AutomationTargetType::SendPreFader:
				fits = project.channels.at(track.channel).format != ChannelFormat::None && lane.target.number >= 1 &&
					lane.target.number <= g_maxSends;
				break;
			case AutomationTargetType::DirectRoute:
				fits = (onBus || project.channels.at(track.channel).format != ChannelFormat::None) &&
					lane.target.number >= 1 && lane.target.number <= g_maxDirectRoutes;
				break;
			case AutomationTargetType::SendLevel:
				fits = project.channels.at(track.channel).format != ChannelFormat::None && lane.target.number >= 1 &&
					lane.target.number <= g_maxSends;
				minimum = g_minChannelVolume;
				maximum = project.maxVolume;
				break;
			case AutomationTargetType::Volume:
			case AutomationTargetType::Pan:
			case AutomationTargetType::PanLeft:
			case AutomationTargetType::PanRight:
				// A VCA fader has a volume without audio, as automationLane.add allows; a bus has its volume.
				fits = onBus || project.channels.at(track.channel).format != ChannelFormat::None ||
					(track.type == TrackType::Vca && lane.target.type == AutomationTargetType::Volume);
				minimum = lane.target.type == AutomationTargetType::Volume ? g_minChannelVolume : -1.0;
				maximum = lane.target.type == AutomationTargetType::Volume ? project.maxVolume : 1.0;
				break;
			case AutomationTargetType::Mute:
				fits =
					project.channels.at(track.channel).format != ChannelFormat::None || track.type == TrackType::Midi;
				maximum = 1.0;
				break;
			case AutomationTargetType::Strip:
			{
				// A parameter of a newer build stays, without playing, like an instrument's that is gone.
				fits = onBus ? !isSurroundPan(lane.target.parameter)
							 : project.channels.at(track.channel).format != ChannelFormat::None;
				const processors::ParameterInfo* parameter = findStripParameter(lane.target.parameter);
				minimum = parameter != nullptr ? parameter->minimum : std::numeric_limits<double>::lowest();
				maximum = parameter != nullptr ? parameter->maximum : std::numeric_limits<double>::max();
				break;
			}
			case AutomationTargetType::Plugin:
			{
				// A slot of the track's channel or of the bus; the plugin's range applies when it plays, like an
				// instrument's.
				const auto slot = project.slots.find(lane.target.slot);
				fits = slot != project.slots.end() &&
					slot->second.channel == (onBus ? lane.bus : project.trackById.at(lane.track).channel);
				minimum = std::numeric_limits<double>::lowest();
				maximum = std::numeric_limits<double>::max();
				break;
			}
			case AutomationTargetType::Instrument:
				// The instrument's range applies when it plays; the instrument may have changed since, and a MIDI
				// track's routing (#639).
				fits = hostsInstrument(track.type) || track.type == TrackType::Midi;
				minimum = std::numeric_limits<double>::lowest();
				maximum = std::numeric_limits<double>::max();
				break;
			case AutomationTargetType::Controller:
			case AutomationTargetType::PitchBend:
			case AutomationTargetType::ChannelPressure:
			case AutomationTargetType::PolyPressure:
				break;
			case AutomationTargetType::MidiEffect:
				// The effect's range applies when it plays; the slot may hold another effect since.
				fits = track.type == TrackType::Midi || track.type == TrackType::Instrument;
				minimum = std::numeric_limits<double>::lowest();
				maximum = std::numeric_limits<double>::max();
				break;
			}
			if (!fits)
			{
				if (warnings != nullptr)
					warnings->push_back(name + " was dropped: its track " + std::to_string(track.id) +
						" has no such parameter (" + target.dump() + ")");
				return std::nullopt;
			}

			const bool levels =
				lane.target.type == AutomationTargetType::Volume || lane.target.type == AutomationTargetType::SendLevel;
			bool limited = false;
			const auto read =
				[&](const Json& list, std::map<ObjectId, AutomationPoint>& points, double low, double high)
			{
				for (const Json& p : list)
				{
					AutomationPoint point;
					point.id = p.at("id").get<ObjectId>();
					const std::string pointName = name + " point " + std::to_string(point.id);
					point.position = {track.timeBase, p.at("position").get<int64_t>()};
					if (point.position.value < 0)
						throw std::invalid_argument(pointName + " has a negative position");
					const double value =
						checkedNumber(p.at("value"), levels ? std::numeric_limits<double>::lowest() : low,
							levels ? std::numeric_limits<double>::max() : high, pointName + " value");
					point.value = std::clamp(value, low, high);
					limited = limited || point.value != value;
					const std::optional<AutomationShape> shape =
						automationShapeFromName(p.at("shape").get<std::string>());
					if (!shape.has_value())
						throw std::invalid_argument(pointName + " has an unknown shape " + p.at("shape").dump());
					point.shape = *shape;
					if (point.shape == AutomationShape::Curve)
						point.curve = checkedNumber(p.value("curve", Json(0.0)), -1.0, 1.0, pointName + " curve");
					point.terminator = p.value("terminator", false);
					points[point.id] = point;
				}
			};
			read(item.at("points"), lane.points, minimum, maximum);
			// The trim curve (#122) of a volume lane: changes of at most the whole range. Files from before it have
			// none.
			const Json noTrim = Json::array();
			const Json& trim = item.contains("trim") ? item.at("trim") : noTrim;
			if (!trim.empty() && lane.target.type != AutomationTargetType::Volume)
				throw std::invalid_argument(name + " has a trim curve, which only volume lanes have");
			if (!trim.empty() && onBus)
				throw std::invalid_argument(name + " is on a bus, which has no trim curve");
			read(trim, lane.trim, minimum - maximum, maximum - minimum);
			if (limited && warnings != nullptr)
				warnings->push_back(name + " had levels beyond the faders' limits, which were set to them");
			return lane;
		}
	}

	Slot readSlot(const Json& item)
	{
		return slotFromJson(item);
	}

	namespace
	{
		template <size_t N>
		std::optional<size_t> indexOf(const std::array<const char*, N>& names, const std::string& name)
		{
			for (size_t i = 0; i < N; ++i)
				if (name == names[i])
					return i;
			return std::nullopt;
		}

		// The arranger as arrangerJson writes it, in the arranger track's time base. Steps of events that aren't
		// there are left out; a project with an arranger track has a chain.
		void arrangerFromJson(Project& project, const Json& json)
		{
			const auto track = std::find_if(project.trackById.begin(), project.trackById.end(),
				[](const auto& entry) { return entry.second.type == TrackType::Arranger; });
			if (track == project.trackById.end())
				return;
			const time::TimeBase base = track->second.timeBase;
			std::set<ObjectId> events;
			for (const Json& item : json.value("events", Json::array()))
			{
				ArrangerEvent event;
				event.id = item.at("id").get<ObjectId>();
				event.name = item.value("name", std::string());
				event.position = {base, item.at("position").get<int64_t>()};
				event.end = {base, item.at("end").get<int64_t>()};
				keepMinimumLength(project, event);
				if (events.insert(event.id).second)
					project.arranger.events.push_back(event);
			}
			for (const Json& item : json.value("chains", Json::array()))
			{
				ArrangerChain chain;
				chain.id = item.at("id").get<ObjectId>();
				chain.name = item.value("name", std::string());
				for (const Json& step : item.value("steps", Json::array()))
				{
					const auto mode = indexOf(g_arrangerRepeatModes, step.value("mode", std::string("normal")));
					const auto event = step.at("event").get<ObjectId>();
					if (events.count(event) != 0)
						chain.steps.push_back({event, std::clamp(step.value("repeats", 1), 1, 999),
							static_cast<ArrangerRepeat>(mode.value_or(0))});
				}
				project.arranger.chains.push_back(std::move(chain));
			}
			if (project.arranger.chains.empty())
				project.arranger.chains.push_back({0, "Chain 1", {}}); // gets an id below
			project.arrangerChain = json.value("chain", ObjectId{0});
			project.arrangerMode = json.value("mode", false);
			project.arrangerJump = static_cast<ArrangerJump>(
				indexOf(g_arrangerJumpModes, json.value("jumpMode", std::string("none"))).value_or(0));
		}

		// The transpose track as transposeJson writes it, in the transpose track's time base, in timeline order.
		void transposeFromJson(Project& project, const Json& json)
		{
			const auto track = std::find_if(project.trackById.begin(), project.trackById.end(),
				[](const auto& entry) { return entry.second.type == TrackType::Transpose; });
			if (track == project.trackById.end())
				return;
			const time::TimeBase base = track->second.timeBase;
			TransposeTrack& transpose = project.transpose;
			for (const Json& item : json.value("events", Json::array()))
				transpose.events.push_back({item.at("id").get<ObjectId>(), {base, item.at("position").get<int64_t>()},
					std::clamp(item.value("value", 0), -24, 24)});
			std::stable_sort(transpose.events.begin(), transpose.events.end(),
				[](const TransposeEvent& a, const TransposeEvent& b) { return a.position.value < b.position.value; });
			transpose.mute = json.value("mute", false);
			transpose.keepInOctave = json.value("keepInOctave", false);
			transpose.lock = json.value("lock", false);
		}

		const std::array<const char*, 5> g_eqBandTypes = {"bell", "lowShelf", "highShelf", "lowCut", "highCut"};

		Json toJson(const CutFilter& filter)
		{
			return {{"on", filter.on}, {"frequency", filter.frequency}, {"slope", filter.slope}};
		}

		// The object at key, or an empty one.
		Json section(const Json& json, const char* key, const std::string& name)
		{
			if (!json.contains(key))
				return Json::object();
			if (!json.at(key).is_object())
				throw std::invalid_argument(name + " must be an object");
			return json.at(key);
		}

		void read(const Json& json, const char* key, bool& value, const std::string& name)
		{
			if (!json.contains(key))
				return;
			if (!json.at(key).is_boolean())
				throw std::invalid_argument(name + "." + key + " must be true or false");
			value = json.at(key).get<bool>();
		}

		// One flag of a speaker's state (p. 829): the flag goes on or off as the key says, the others stay.
		void read(const Json& json, const char* key, uint8_t& flags, uint8_t flag, const std::string& name)
		{
			if (!json.contains(key))
				return;
			if (!json.at(key).is_boolean())
				throw std::invalid_argument(name + "." + key + " must be true or false");
			if (json.at(key).get<bool>())
				flags |= flag;
			else
				flags &= static_cast<uint8_t>(~flag);
		}

		void read(
			const Json& json, const char* key, double& value, double minimum, double maximum, const std::string& name)
		{
			if (!json.contains(key))
				return;
			if (!json.at(key).is_number())
				throw std::invalid_argument(name + "." + key + " must be a number");
			value = checkedNumber(json.at(key), minimum, maximum, name + "." + key);
		}

		// One setting of a strip module's object (g_stripFields).
		void read(const Json& json, const StripField& field, StripModules& modules)
		{
			const processors::ParameterInfo* info = findStripParameter(field.id);
			if (info == nullptr || !json.contains(field.key))
				return;
			const std::string module = std::string("strip.") + field.module;
			double& value = modules.*field.member;
			if (field.choices.front() != nullptr)
			{
				const Json& given = json.at(field.key);
				const size_t count = choiceCount(field);
				std::string names;
				for (size_t i = 0; i < count; ++i)
				{
					if (given == field.choices.at(i))
					{
						value = static_cast<double>(i);
						return;
					}
					if (i > 0)
						names += i + 1 == count ? " or " : ", ";
					names += field.choices.at(i);
				}
				throw std::invalid_argument(module + "." + field.key + " must be " + names);
			}
			if (info->stepped)
			{
				bool on = value >= 0.5;
				read(json, field.key, on, module);
				value = on ? 1.0 : 0.0;
			}
			else
			{
				read(json, field.key, value, info->minimum, info->maximum, module);
			}
		}

		void read(const Json& json, const char* key, CutFilter& filter, double minimum, const std::string& name)
		{
			const std::string what = name + "." + key;
			const Json given = section(json, key, what);
			read(given, "on", filter.on, what);
			read(given, "frequency", filter.frequency, minimum, 20000.0, what);
			if (given.contains("slope"))
			{
				const Json& slope = given.at("slope");
				const std::array<int64_t, 5> slopes = {6, 12, 24, 36, 48};
				if (!slope.is_number_integer() ||
					std::find(slopes.begin(), slopes.end(), slope.get<int64_t>()) == slopes.end())
					throw std::invalid_argument(what + ".slope must be 6, 12, 24, 36 or 48");
				filter.slope = slope.get<int>();
			}
		}

		void read(const Json& json, int number, EqBand& band)
		{
			const std::string name = "eq band " + std::to_string(number);
			read(json, "on", band.on, name);
			read(json, "frequency", band.frequency, 20.0, 20000.0, name);
			read(json, "gain", band.gain, -24.0, 24.0, name);
			read(json, "q", band.q, 0.1, 12.0, name);
			if (!json.contains("type"))
				return;
			// Bands 2 and 3 are always bells; band 1 can be a low shelf or cut, band 4 a high one.
			const Json& type = json.at("type");
			const auto position = static_cast<size_t>(std::find(g_eqBandTypes.begin(), g_eqBandTypes.end(),
														  type.is_string() ? type.get<std::string>() : std::string()) -
				g_eqBandTypes.begin());
			const auto index = static_cast<EqBandType>(position);
			const bool fits = position < g_eqBandTypes.size() &&
				(index == EqBandType::Bell ||
					(number == 1 && (index == EqBandType::LowShelf || index == EqBandType::LowCut)) ||
					(number == 4 && (index == EqBandType::HighShelf || index == EqBandType::HighCut)));
			if (!fits)
				throw std::invalid_argument(name + " can't be of type " + type.dump());
			band.type = index;
		}
		template <typename Integer> void readInteger(const Json& json, const char* key, Integer& value, int64_t minimum,
			int64_t maximum, const std::string& name)
		{
			if (!json.contains(key))
				return;
			const Json& given = json.at(key);
			if (!given.is_number_integer() || given.get<int64_t>() < minimum || given.get<int64_t>() > maximum)
				throw std::invalid_argument(name + "." + key + " must be a whole number from " +
					std::to_string(minimum) + " to " + std::to_string(maximum));
			value = static_cast<Integer>(given.get<int64_t>());
		}

		// A multiplier as [numerator, denominator], each from 1 to 16.
		void readFraction(const Json& json, const char* key, std::array<int, 2>& value, const std::string& name)
		{
			if (!json.contains(key))
				return;
			const Json& given = json.at(key);
			const auto fits = [](const Json& number)
			{ return number.is_number_integer() && number.get<int64_t>() >= 1 && number.get<int64_t>() <= 16; };
			if (!given.is_array() || given.size() != 2 || !fits(given[0]) || !fits(given[1]))
				throw std::invalid_argument(
					name + "." + key + " must be a numerator and a denominator, [n, d], each from 1 to 16");
			value = {given[0].get<int>(), given[1].get<int>()};
		}

		// The random or range modifiers: an array of at most two objects, each changing only what it has.
		template <typename Modifier, typename Read>
		void readPair(const Json& json, const char* key, std::array<Modifier, 2>& modifiers, Read read)
		{
			if (!json.contains(key))
				return;
			const Json& given = json.at(key);
			if (!given.is_array() || given.size() > 2)
				throw std::invalid_argument(
					std::string("modifiers.") + key + " must be an array of at most two objects");
			for (size_t i = 0; i < given.size(); ++i)
			{
				const std::string name = std::string("modifiers.") + key + "[" + std::to_string(i) + "]";
				if (!given[i].is_object())
					throw std::invalid_argument(name + " must be an object");
				read(given[i], modifiers[i], name);
			}
		}

		template <typename Target> void readTarget(const Json& json, Target& target,
			std::optional<Target> (*fromString)(const std::string&), const std::string& name, const char* names)
		{
			if (!json.contains("target"))
				return;
			const Json& given = json.at("target");
			const std::optional<Target> found = given.is_string() ? fromString(given.get<std::string>()) : std::nullopt;
			if (!found)
				throw std::invalid_argument(name + ".target must be " + names);
			target = *found;
		}
	}

	Json pannerSurroundToJson(const SurroundPan& settings)
	{
		Json json = Json::object();
		for (size_t i = 0; i < g_pannerFieldCount; ++i)
		{
			const SurroundField& field = g_surroundFields[i];
			const double value = settings.*field.member;
			json[field.key] = field.flag ? Json(value >= 0.5) : Json(value);
		}
		return json;
	}

	void readPannerSurround(const Json& json, SurroundPan& settings, const std::string& name)
	{
		if (!json.is_object())
			throw std::invalid_argument(name + " must be an object");
		for (size_t i = 0; i < g_pannerFieldCount; ++i)
		{
			const SurroundField& field = g_surroundFields[i];
			if (!json.contains(field.key))
				continue;
			const processors::ParameterInfo* info = findStripParameter(static_cast<uint32_t>(field.id));
			const double low = info != nullptr ? info->minimum : -180.0;
			const double high = info != nullptr ? info->maximum : 180.0;
			if (!field.flag)
			{
				settings.*field.member = checkedNumber(json.at(field.key), low, high, name + "." + field.key);
				continue;
			}
			const Json& value = json.at(field.key);
			if (!value.is_boolean() && !value.is_number())
				throw std::invalid_argument(name + "." + field.key + " must be true or false");
			bool on = false;
			if (value.is_boolean())
				on = value.get<bool>();
			else
				on = value.get<double>() >= 0.5;
			settings.*field.member = on ? 1.0 : 0.0;
		}
	}

	Json speakerStatesToJson(const SpeakerStates& states)
	{
		Json speakers = Json::object();
		for (size_t i = 0; i < g_speakerCount; ++i)
			if (const uint8_t flags = states.flags[i]; flags != 0)
				speakers[speakerName(static_cast<Speaker>(i))] = {{"solo", (flags & SpeakerStates::Solo) != 0},
					{"mute", (flags & SpeakerStates::Mute) != 0}, {"disabled", (flags & SpeakerStates::Disabled) != 0}};
		return speakers;
	}

	void readSpeakerStates(const Json& json, SpeakerStates& states, const std::string& name)
	{
		if (!json.is_object())
			throw std::invalid_argument(name + " must be an object");
		for (const auto& [speakerKey, state] : json.items())
		{
			const std::optional<Speaker> speaker = speakerFromName(speakerKey);
			if (!speaker.has_value())
			{
				std::string message = name;
				throw std::invalid_argument(message.append(" has no speaker named \"").append(speakerKey).append("\""));
			}
			std::string where = name;
			where.append(".").append(speakerKey);
			if (!state.is_object())
				throw std::invalid_argument(where + " must be an object");
			uint8_t& flags = states.at(*speaker);
			read(state, "solo", flags, SpeakerStates::Solo, where);
			read(state, "mute", flags, SpeakerStates::Mute, where);
			read(state, "disabled", flags, SpeakerStates::Disabled, where);
		}
	}

	void readSendPanning(Send& send, const Json& json)
	{
		send.pan = checkedNumber(json.value("pan", Json(0.0)), -1.0, 1.0, "send pan");
		send.panLeft = checkedNumber(json.value("panLeft", Json(-1.0)), -1.0, 1.0, "send panLeft");
		send.panRight = checkedNumber(json.value("panRight", Json(1.0)), -1.0, 1.0, "send panRight");
		const std::string mode = json.value("panner", std::string("balance"));
		if (mode != "balance" && mode != "combined")
			throw std::invalid_argument("a send panner must be balance or combined");
		send.panner = mode == "combined" ? StereoPanner::Combined : StereoPanner::Balance;
		// Old post-fader sends inherited the channel pan; pre-fader sends did not.
		const bool hasPan =
			json.contains("pan") || json.contains("panLeft") || json.contains("panRight") || json.contains("panner");
		send.linkPan = json.value("linkPan", !hasPan && !send.preFader);
		if (json.contains("surround"))
			readPannerSurround(json.at("surround"), send.surround, "send surround");
		if (json.contains("speakerStates"))
			readSpeakerStates(json.at("speakerStates"), send.speakers, "send speakerStates");
	}

	void linkSendPannersLikeTheFile(std::array<Send, g_maxSends>& sends, size_t count)
	{
		count = std::min(count, g_maxSends);
		if (count == 0 ||
			!std::all_of(sends.begin(), sends.begin() + static_cast<std::ptrdiff_t>(count),
				[](const Send& send) { return send.linkPan; }))
			return;
		for (size_t s = count; s < g_maxSends; ++s)
			sends[s].linkPan = true;
	}

	Json toJson(const ChannelSections& sections, bool bus)
	{
		Json bands = Json::array();
		for (size_t i = 0; i < sections.eq.size(); ++i)
		{
			const EqBand& band = sections.eq[i];
			bands.push_back({{"band", i + 1}, {"on", band.on}, {"type", g_eqBandTypes[static_cast<size_t>(band.type)]},
				{"frequency", band.frequency}, {"gain", band.gain}, {"q", band.q}});
		}
		const StripGate& gate = sections.gate;
		const StripCompressor& compressor = sections.compressor;
		const StripLimiter& limiter = sections.limiter;
		Json json = {{"pre",
						 {{"gain", sections.gain}, {"phase", sections.phase}, {"lowCut", toJson(sections.lowCut)},
							 {"highCut", toJson(sections.highCut)}}},
			{"eq", {{"bypass", sections.eqBypass}, {"bands", std::move(bands)}}},
			{"strip",
				{{"gate",
					 {{"on", gate.on}, {"threshold", gate.threshold}, {"range", gate.range}, {"attack", gate.attack},
						 {"release", gate.release}}},
					{"compressor",
						{{"on", compressor.on}, {"threshold", compressor.threshold}, {"ratio", compressor.ratio},
							{"attack", compressor.attack}, {"release", compressor.release},
							{"makeup", compressor.makeup}}},
					{"limiter",
						{{"on", limiter.on}, {"threshold", limiter.threshold}, {"release", limiter.release}}}}}};
		for (const StripField& field : g_stripFields)
		{
			const double value = sections.modules.*field.member;
			const processors::ParameterInfo* info = findStripParameter(field.id);
			Json& given = json["strip"][field.module][field.key];
			if (field.choices.front() != nullptr)
				given = field.choices.at(static_cast<size_t>(std::lround(value)));
			else if (info != nullptr && info->stepped)
				given = value >= 0.5;
			else
				given = value;
		}
		Json order = Json::array();
		for (const StripPlace place : sections.stripOrder)
			order.push_back(g_stripPlaces.at(static_cast<size_t>(place)));
		json["strip"]["order"] = std::move(order);
		json["strip"]["preInserts"] = sections.stripPreInserts;
		if (!bus)
		{
			for (const SurroundField& field : g_surroundFields)
			{
				const double value = sections.surround.*field.member;
				json["surround"][field.key] = field.flag ? Json(value >= 0.5) : Json(value);
			}
			Json objectZones = Json::array();
			for (const ObjectZone zone : {ObjectZone::Front, ObjectZone::Rear, ObjectZone::Left, ObjectZone::Right})
				if ((sections.surround.objectZones & static_cast<uint8_t>(zone)) != 0)
					objectZones.push_back(objectZoneName(zone));
			json["surround"]["objectZones"] = std::move(objectZones);
			json["surround"]["speakerSnap"] = sections.surround.speakerSnap;
			json["surround"]["objectSize"] = sections.surround.objectSize;
			json["speakerStates"] = speakerStatesToJson(sections.speakers);
			json["converter"] = formatConverterToJson(sections.converter);
		}
		return json;
	}

	std::vector<ExpressionPoint> expressionsFromJson(
		const Json& json, const std::string& name, time::Ticks longest, bool loading)
	{
		std::vector<ExpressionPoint> points;
		for (size_t i = 0; i < json.size(); ++i)
		{
			const Json& item = json.at(i);
			const std::string where = name + "[" + std::to_string(i) + "]";
			const auto typeName = item.at("type").get<std::string>();
			const std::optional<uint32_t> type = expressionFromName(typeName);
			if (!type && loading)
				continue;
			if (!type)
			{
				std::string message = where + ".type: there is no expression ";
				message += typeName;
				throw std::invalid_argument(message);
			}
			ExpressionPoint point;
			point.type = *type;
			point.position = item.at("position").get<time::Ticks>();
			if (point.position < 0 && loading)
				point.position = 0;
			if (point.position < 0)
				throw std::invalid_argument(where + ".position must not be negative");
			if (point.position > longest && !loading)
				throw std::invalid_argument(
					where + ".position must be at most " + std::to_string(longest) + ", the longest project");
			if (isKnownExpression(*type))
			{
				const auto [minimum, maximum] = expressionRange(*type);
				point.value = loading ? std::clamp(item.at("value").get<double>(), minimum, maximum)
									  : checkedNumber(item.at("value"), minimum, maximum, where + ".value");
			}
			else
			{
				// Only the plugin knows its own expressions' ranges.
				const double value = item.at("value").get<double>();
				if (!std::isfinite(value))
				{
					if (loading)
						continue;
					throw std::invalid_argument(where + ".value must be a finite number");
				}
				point.value = value;
			}
			points.push_back(point);
		}
		std::stable_sort(points.begin(), points.end(),
			[](const ExpressionPoint& a, const ExpressionPoint& b) { return a.position < b.position; });
		return points;
	}

	Json expressionTypeSchema()
	{
		return {{"type", "string"}, {"maxLength", 64},
			{"description",
				"A common expression (volume, pan, tuning, vibrato, expression, brightness, pressure), a MIDI kind "
				"(pitchBend, aftertouch, polyPressure, cc0 to cc127), or plugin<id> for a plugin's own expression "
				"from 65536 on. MIDI expression values are 0-1; pitchBend is centered at 0.5."}};
	}

	Json expressionsSchema()
	{
		return {{"type", "array"},
			{"items",
				{{"type", "object"}, {"additionalProperties", false}, {"required", {"type", "position", "value"}},
					{"properties",
						{{"type", expressionTypeSchema()}, {"position", {{"type", "integer"}}},
							{"value", {{"type", "number"}}}}}}}};
	}

	Json noteExpressionJson(const plugin::NoteExpressionInfo& info)
	{
		return {{"id", info.id}, {"type", expressionTypeName(info.id)}, {"name", info.name},
			{"shortName", info.shortName}, {"unit", info.unit}, {"minimum", info.minValue}, {"maximum", info.maxValue},
			{"default", info.defaultValue}, {"stepCount", info.stepCount},
			{"bipolar", (info.flags & plugin::NoteExpressionInfo::Bipolar) != 0},
			{"oneShot", (info.flags & plugin::NoteExpressionInfo::OneShot) != 0},
			{"absolute", (info.flags & plugin::NoteExpressionInfo::Absolute) != 0}};
	}

	plugin::NoteExpressionInfo noteExpressionFromJson(const Json& json)
	{
		plugin::NoteExpressionInfo info;
		info.id = json.at("id").get<uint32_t>();
		info.name = json.at("name").get<std::string>();
		info.shortName = json.at("shortName").get<std::string>();
		info.unit = json.at("unit").get<std::string>();
		info.minValue = json.at("minimum").get<double>();
		info.maxValue = json.at("maximum").get<double>();
		info.defaultValue = json.at("default").get<double>();
		info.stepCount = json.at("stepCount").get<uint32_t>();
		info.flags = (json.value("bipolar", false) ? uint32_t{plugin::NoteExpressionInfo::Bipolar} : 0U) |
			(json.value("oneShot", false) ? uint32_t{plugin::NoteExpressionInfo::OneShot} : 0U) |
			(json.value("absolute", false) ? uint32_t{plugin::NoteExpressionInfo::Absolute} : 0U);
		return info;
	}

	Json noteExpressionSchema()
	{
		const Json number = {{"type", "number"}};
		const Json boolean = {{"type", "boolean"}};
		return {{"type", "object"}, {"additionalProperties", false},
			{"required",
				{"id", "type", "name", "shortName", "unit", "minimum", "maximum", "default", "stepCount", "bipolar",
					"oneShot", "absolute"}},
			{"properties",
				{{"id", {{"type", "integer"}, {"minimum", 0}}}, {"type", expressionTypeSchema()},
					{"name", {{"type", "string"}}}, {"shortName", {{"type", "string"}}}, {"unit", {{"type", "string"}}},
					{"minimum", number}, {"maximum", number}, {"default", number},
					{"stepCount", {{"type", "integer"}, {"minimum", 0}}}, {"bipolar", boolean}, {"oneShot", boolean},
					{"absolute", boolean}}}};
	}

	Json toJson(const NoteExpressionSetup& setup)
	{
		Json inputs = Json::array();
		for (const auto& [type, input] : setup.inputs)
		{
			std::string message = "none";
			if (input.message)
				message = *input.message == ExpressionInput::g_polyPressure ? "polyPressure"
																			: midi::messageName(*input.message);
			inputs.push_back({{"type", g_pointExpressionNames.at(static_cast<size_t>(type))}, {"input", message},
				{"min", input.min}, {"max", input.max}});
		}
		Json hidden = Json::array();
		for (const plugin::NoteExpression type : setup.hidden)
			hidden.push_back(g_pointExpressionNames.at(static_cast<size_t>(type)));
		Json colors = Json::array();
		for (const auto& [type, color] : setup.colors)
			colors.push_back({{"type", g_pointExpressionNames.at(static_cast<size_t>(type))}, {"color", color}});
		return {{"bypass", setup.bypass}, {"recordMidi", setup.recordMidi}, {"overdub", setup.overdub},
			{"latchBuffer", setup.latchBuffer}, {"inputs", std::move(inputs)}, {"hidden", std::move(hidden)},
			{"colors", std::move(colors)}};
	}

	NoteExpressionSetup noteExpressionFromJson(const Json& json, const NoteExpressionSetup& fallback, bool loading)
	{
		if (!json.is_object())
			throw std::invalid_argument("noteExpression must be an object");
		NoteExpressionSetup setup = fallback;
		read(json, "bypass", setup.bypass, "noteExpression");
		read(json, "recordMidi", setup.recordMidi, "noteExpression");
		read(json, "overdub", setup.overdub, "noteExpression");
		read(json, "latchBuffer", setup.latchBuffer, "noteExpression");
		// An expression by its name; unknown ones are refused, or left out when loading.
		const auto expression = [loading](const Json& named, const char* where,
									size_t count) -> std::optional<plugin::NoteExpression>
		{
			const auto name = named.get<std::string>();
			const auto index =
				static_cast<size_t>(std::find(g_pointExpressionNames.begin(), g_pointExpressionNames.end(), name) -
					g_pointExpressionNames.begin());
			if (index < count)
				return static_cast<plugin::NoteExpression>(index);
			if (!loading)
				throw std::invalid_argument(
					std::string("noteExpression.") + where + ": there is no expression " + name);
			return std::nullopt;
		};
		if (json.contains("hidden"))
		{
			setup.hidden.clear();
			for (const Json& named : json.at("hidden"))
				if (const std::optional<plugin::NoteExpression> type =
						expression(named, "hidden", g_pointExpressionNames.size()))
					setup.hidden.insert(*type);
		}
		// Parameter Colors (#2120): "#rrggbb", or empty for the theme's; a project file's other values are dropped.
		for (const Json& item : json.value("colors", Json::array()))
		{
			const std::optional<plugin::NoteExpression> type =
				expression(item.at("type"), "colors", g_pointExpressionNames.size());
			const auto color = item.value("color", std::string());
			if (!color.empty() && !isColor(color) && !loading)
				throw std::invalid_argument("noteExpression.colors: a color must be #rrggbb or empty, not " + color);
			if (!type)
				continue;
			if (isColor(color))
				setup.colors[*type] = color;
			else
				setup.colors.erase(*type);
		}
		for (const Json& item : json.value("inputs", Json::array()))
		{
			const std::optional<plugin::NoteExpression> known =
				expression(item.at("type"), "inputs", g_pointExpressionNames.size());
			if (!known)
				continue;
			const plugin::NoteExpression type = *known;
			const std::string name = g_pointExpressionNames.at(static_cast<size_t>(type));
			const auto found = setup.inputs.find(type);
			ExpressionInput input = found != setup.inputs.end() ? found->second : ExpressionInput::none(type);
			const std::string where = "noteExpression.inputs." + name;
			if (item.contains("input"))
			{
				const auto message = item.at("input").get<std::string>();
				if (message == "polyPressure")
					input.message = ExpressionInput::g_polyPressure;
				else
					input.message = midi::messageNamed(message);
				if (!input.message && message != "none" && !loading)
					throw std::invalid_argument(
						(where + ".input must be none, pitchBend, aftertouch, polyPressure or cc0 to cc127, not ") +=
						message);
			}
			const auto [minimum, maximum] = expressionRange(type);
			for (const auto& [key, value] : {std::pair{"min", &input.min}, std::pair{"max", &input.max}})
			{
				if (!item.contains(key))
					continue;
				const auto number = item.at(key).get<double>();
				if (!loading && (number < minimum || number > maximum))
					throw std::invalid_argument(
						where + "." + key + " must be " + numberText(minimum) + " to " + numberText(maximum));
				*value = std::clamp(number, minimum, maximum);
			}
			if (input == ExpressionInput::none(type))
				setup.inputs.erase(type);
			else
				setup.inputs[type] = input;
		}
		return setup;
	}

	ChannelSections sectionsFromJson(const Json& json, const ChannelSections& fallback)
	{
		ChannelSections sections = fallback;
		const Json pre = section(json, "pre", "pre");
		read(pre, "gain", sections.gain, -24.0, 24.0, "pre");
		read(pre, "phase", sections.phase, "pre");
		read(pre, "lowCut", sections.lowCut, 20.0, "pre");
		read(pre, "highCut", sections.highCut, 50.0, "pre");

		const Json eq = section(json, "eq", "eq");
		read(eq, "bypass", sections.eqBypass, "eq");
		if (eq.contains("bands"))
		{
			if (!eq.at("bands").is_array())
				throw std::invalid_argument("eq.bands must be an array");
			for (const Json& band : eq.at("bands"))
			{
				const Json number = band.is_object() ? band.value("band", Json()) : Json();
				if (!number.is_number_integer() || number.get<int64_t>() < 1 || number.get<int64_t>() > 4)
					throw std::invalid_argument("each of eq.bands must have a band from 1 to 4");
				read(band, number.get<int>(), sections.eq[number.get<size_t>() - 1]);
			}
		}

		const Json strip = section(json, "strip", "strip");
		const Json gate = section(strip, "gate", "strip.gate");
		StripGate& g = sections.gate;
		read(gate, "on", g.on, "strip.gate");
		read(gate, "threshold", g.threshold, -80.0, 0.0, "strip.gate");
		read(gate, "range", g.range, -80.0, 0.0, "strip.gate");
		read(gate, "attack", g.attack, 0.01, 100.0, "strip.gate");
		read(gate, "release", g.release, 1.0, 4000.0, "strip.gate");
		const Json compressor = section(strip, "compressor", "strip.compressor");
		StripCompressor& c = sections.compressor;
		read(compressor, "on", c.on, "strip.compressor");
		read(compressor, "threshold", c.threshold, -60.0, 0.0, "strip.compressor");
		read(compressor, "ratio", c.ratio, 1.0, 20.0, "strip.compressor");
		read(compressor, "attack", c.attack, 0.1, 100.0, "strip.compressor");
		read(compressor, "release", c.release, 10.0, 2000.0, "strip.compressor");
		read(compressor, "makeup", c.makeup, 0.0, 24.0, "strip.compressor");
		const Json limiter = section(strip, "limiter", "strip.limiter");
		StripLimiter& l = sections.limiter;
		read(limiter, "on", l.on, "strip.limiter");
		read(limiter, "threshold", l.threshold, -30.0, 0.0, "strip.limiter");
		read(limiter, "release", l.release, 1.0, 1000.0, "strip.limiter");
		for (const StripField& field : g_stripFields)
			read(section(strip, field.module, std::string("strip.") + field.module), field, sections.modules);
		read(strip, "preInserts", sections.stripPreInserts, "strip");
		if (strip.contains("order"))
		{
			const Json& order = strip.at("order");
			std::set<size_t> places;
			if (order.is_array() && order.size() == g_stripPlaces.size())
				for (size_t i = 0; i < order.size(); ++i)
				{
					const auto place = static_cast<size_t>(
						std::find(g_stripPlaces.begin(), g_stripPlaces.end(), order[i]) - g_stripPlaces.begin());
					if (place == g_stripPlaces.size())
						break;
					places.insert(place);
					sections.stripOrder.at(i) = static_cast<StripPlace>(place);
				}
			if (places.size() != g_stripPlaces.size())
				throw std::invalid_argument(
					"strip.order must have gate, compressor, equalizer, tools, saturation and limiter, each once");
		}
		const Json surround = section(json, "surround", "surround");
		for (const SurroundField& field : g_surroundFields)
			if (const processors::ParameterInfo* info = findStripParameter(static_cast<uint32_t>(field.id)))
			{
				if (!field.flag)
				{
					read(
						surround, field.key, sections.surround.*field.member, info->minimum, info->maximum, "surround");
					continue;
				}
				if (!surround.contains(field.key))
					continue;
				const Json& value = surround.at(field.key);
				if (!value.is_boolean() && !value.is_number())
					throw std::invalid_argument(std::string("surround.") + field.key + " must be true or false");
				bool on = false;
				if (value.is_boolean())
					on = value.get<bool>();
				else
					on = value.get<double>() >= 0.5;
				sections.surround.*field.member = on ? 1.0 : 0.0;
			}
		if (surround.contains("objectZones"))
		{
			const Json& list = surround.at("objectZones");
			if (!list.is_array())
				throw std::invalid_argument("surround.objectZones must be an array");
			if (list.empty())
				throw std::invalid_argument("surround.objectZones must name at least one zone");
			uint8_t mask = 0;
			for (const Json& item : list)
			{
				if (!item.is_string())
					throw std::invalid_argument("surround.objectZones must be an array of strings");
				const std::string name = item.get<std::string>();
				const std::optional<ObjectZone> zone = objectZoneFromName(name);
				if (!zone.has_value())
					throw std::invalid_argument("surround.objectZones has no zone named \"" + name + "\"");
				mask |= static_cast<uint8_t>(*zone);
			}
			sections.surround.objectZones = mask;
		}
		if (surround.contains("speakerSnap"))
		{
			const Json& value = surround.at("speakerSnap");
			if (!value.is_boolean())
				throw std::invalid_argument("surround.speakerSnap must be true or false");
			sections.surround.speakerSnap = value.get<bool>();
		}
		read(surround, "objectSize", sections.surround.objectSize, 0.0, 100.0, "surround");
		readSpeakerStates(section(json, "speakerStates", "speakerStates"), sections.speakers, "speakerStates");
		if (json.contains("converter"))
			sections.converter = formatConverterFromJson(json.at("converter"), sections.converter, "converter");
		return sections;
	}

	Json toJson(const midi::Modifiers& modifiers)
	{
		Json random = Json::array();
		for (const midi::RandomModifier& r : modifiers.random)
			random.push_back({{"target", midi::toString(r.target)}, {"minimum", r.minimum}, {"maximum", r.maximum}});
		Json range = Json::array();
		for (const midi::RangeModifier& r : modifiers.range)
			range.push_back({{"target", midi::toString(r.target)}, {"minimum", r.minimum}, {"maximum", r.maximum}});
		return {{"bypass", modifiers.bypass}, {"transpose", modifiers.transpose},
			{"velocityShift", modifiers.velocityShift}, {"velocityCompression", modifiers.velocityCompression},
			{"lengthCompression", modifiers.lengthCompression}, {"random", std::move(random)},
			{"range", std::move(range)}, {"applyTuning", modifiers.applyTuning},
			{"useForAnalysis", modifiers.useForAnalysis}};
	}

	midi::Modifiers modifiersFromJson(const Json& json, const midi::Modifiers& fallback)
	{
		if (!json.is_object())
			throw std::invalid_argument("modifiers must be an object");
		midi::Modifiers modifiers = fallback;
		read(json, "bypass", modifiers.bypass, "modifiers");
		readInteger(json, "transpose", modifiers.transpose, -127, 127, "modifiers");
		readInteger(json, "velocityShift", modifiers.velocityShift, -127, 127, "modifiers");
		readFraction(json, "velocityCompression", modifiers.velocityCompression, "modifiers");
		readFraction(json, "lengthCompression", modifiers.lengthCompression, "modifiers");
		readPair(json, "random", modifiers.random,
			[](const Json& given, midi::RandomModifier& random, const std::string& name)
			{
				readTarget(given, random.target, &midi::randomTargetFromString, name,
					"off, position, pitch, velocity or length");
				const bool ticks =
					random.target == midi::RandomTarget::Position || random.target == midi::RandomTarget::Length;
				const int64_t limit = ticks ? midi::g_maxRandomTicks : 127;
				readInteger(given, "minimum", random.minimum, -limit, limit, name);
				readInteger(given, "maximum", random.maximum, -limit, limit, name);
				// A new target keeps the values that fit it.
				random.minimum = std::clamp(random.minimum, -limit, limit);
				random.maximum = std::clamp(random.maximum, -limit, limit);
				if (random.minimum > random.maximum)
					throw std::invalid_argument(name + ".minimum must not be above its maximum");
			});
		readPair(json, "range", modifiers.range,
			[](const Json& given, midi::RangeModifier& range, const std::string& name)
			{
				readTarget(given, range.target, &midi::rangeTargetFromString, name,
					"off, velocityLimit, velocityFilter, noteLimit or noteFilter");
				readInteger(given, "minimum", range.minimum, 0, 127, name);
				readInteger(given, "maximum", range.maximum, 0, 127, name);
				if (range.minimum > range.maximum)
					throw std::invalid_argument(name + ".minimum must not be above its maximum");
			});
		read(json, "applyTuning", modifiers.applyTuning, "modifiers");
		read(json, "useForAnalysis", modifiers.useForAnalysis, "modifiers");
		return modifiers;
	}

	Json toJson(const midi::EffectRack& rack, bool sends)
	{
		Json slots = Json::array();
		for (const midi::EffectSlot& slot : rack.slots)
		{
			Json parameters = Json::object();
			if (const processors::BuiltinInfo* info = processors::findMidiEffect(slot.effect))
				for (size_t i = 0; i < info->parameters.size() && i < slot.parameters.size(); ++i)
				{
					const processors::ParameterInfo& parameter = info->parameters[i];
					parameters[processors::parameterKey(parameter)] = parameter.stepped
						? Json(static_cast<int64_t>(std::llround(slot.parameters[i])))
						: Json(slot.parameters[i]);
				}
			slots.push_back({{"effect", slot.effect}, {"on", slot.on}, {"parameters", std::move(parameters)}});
			for (const midi::KeyChord& chord : slot.chords) // none: no chords entry
				slots.back()["chords"].push_back(
					{{"key", chord.key}, {"chord", chord.chord}, {"pitches", chord.pitches}});
			if (sends)
				slots.back()["output"] = slot.port.empty() ? Json(slot.output) : Json(slot.port);
		}
		Json json = {{"bypass", rack.bypass}, {"slots", std::move(slots)}};
		if (sends)
			json["pre"] = rack.pre;
		else
			json["divider"] = rack.divider;
		return json;
	}

	namespace
	{
		// The chord generator's chords of single keys, in the order of the keys, one a key: the last given.
		std::vector<midi::KeyChord> keyChordsFromJson(
			const Json& json, const std::string& effect, const std::string& name)
		{
			if (!json.is_array())
				throw std::invalid_argument(name + " must be an array");
			if (!json.empty() && effect != "chordGenerator")
				throw std::invalid_argument(name + ": only the chord generator has chords");
			const auto isNote = [](const Json& value)
			{ return value.is_number_integer() && value.get<int64_t>() >= 0 && value.get<int64_t>() <= 127; };
			std::map<uint8_t, midi::KeyChord> chords;
			for (const Json& item : json)
			{
				if (!item.is_object() || !item.contains("key") || !isNote(item.at("key")) ||
					!item.value("chord", Json(std::string())).is_string() || !item.contains("pitches") ||
					!item.at("pitches").is_array() || item.at("pitches").empty() ||
					!std::all_of(item.at("pitches").begin(), item.at("pitches").end(), isNote))
					throw std::invalid_argument(
						name + " must have a key (0 to 127), pitches (MIDI notes) and a name as chord each");
				midi::KeyChord chord;
				chord.key = item.at("key").get<uint8_t>();
				chord.chord = item.value("chord", std::string());
				chord.pitches = item.at("pitches").get<std::vector<int>>();
				chords[chord.key] = std::move(chord);
			}
			std::vector<midi::KeyChord> result;
			result.reserve(chords.size());
			for (auto& [key, chord] : chords)
				result.push_back(std::move(chord));
			return result;
		}
	}

	midi::EffectRack effectRackFromJson(const Json& json, const midi::EffectRack& fallback, bool sends)
	{
		const std::string section = sends ? "midiSends" : "midiInserts";
		if (!json.is_object())
			throw std::invalid_argument(section + " must be an object");
		midi::EffectRack rack = fallback;
		read(json, "bypass", rack.bypass, section);
		if (!sends && json.contains("pre"))
			throw std::invalid_argument(section + ".pre: only the MIDI sends play before the inserts");
		read(json, "pre", rack.pre, section);
		if (sends && json.contains("divider"))
			throw std::invalid_argument(section + ".divider: only the MIDI inserts have a divider");
		if (json.contains("divider"))
		{
			const Json& divider = json.at("divider");
			if (!divider.is_number_integer() || divider.get<int64_t>() < 0 ||
				divider.get<int64_t>() > static_cast<int64_t>(midi::g_effectSlots))
				throw std::invalid_argument(
					section + ".divider must be a whole number from 0 to " + std::to_string(midi::g_effectSlots));
			rack.divider = static_cast<uint8_t>(divider.get<int64_t>());
		}
		if (!json.contains("slots"))
			return rack;
		const Json& slots = json.at("slots");
		if (!slots.is_array() || slots.size() > midi::g_effectSlots)
			throw std::invalid_argument(
				section + ".slots must be an array of at most " + std::to_string(midi::g_effectSlots) + " objects");
		const auto number = [](double value)
		{
			std::ostringstream text;
			text << value;
			return text.str();
		};
		for (size_t s = 0; s < slots.size(); ++s)
		{
			const Json& given = slots[s];
			const std::string name = section + ".slots[" + std::to_string(s) + "]";
			if (!given.is_object())
				throw std::invalid_argument(name + " must be an object");
			midi::EffectSlot& slot = rack.slots[s];
			read(given, "on", slot.on, name);
			if (given.contains("output"))
			{
				const Json& output = given.at("output");
				if (!sends)
					throw std::invalid_argument(name + ".output: only the MIDI sends play to another output");
				if (!output.is_string() && (!output.is_number_integer() || output.get<int64_t>() < 0))
					throw std::invalid_argument(
						name + ".output must be a channel id, a MIDI output port key, or 0 for the track's output");
				slot.port = output.is_string() ? output.get<std::string>() : std::string();
				slot.output = output.is_string() ? 0 : output.get<uint64_t>();
			}
			if (given.contains("effect"))
			{
				const Json& effect = given.at("effect");
				const std::string id = effect.is_string() ? effect.get<std::string>() : std::string("?");
				const processors::BuiltinInfo* info = processors::findMidiEffect(id);
				if (!id.empty() && info == nullptr)
					throw std::invalid_argument(name +
						".effect must be a built-in MIDI effect (midiEffect.list) or empty, not " + effect.dump());
				if (id != slot.effect) // another effect starts from its defaults
				{
					// A send whose effect is removed plays nowhere: an output the inspector doesn't show any more
					// mustn't count as a loop (#1149).
					if (id.empty() && !given.contains("output"))
					{
						slot.output = 0;
						slot.port.clear();
					}
					slot.effect = id;
					slot.chords.clear();
					slot.parameters.clear();
					if (info != nullptr)
						for (const processors::ParameterInfo& parameter : info->parameters)
							slot.parameters.push_back(parameter.defaultValue);
				}
			}
			if (given.contains("chords"))
				slot.chords = keyChordsFromJson(given.at("chords"), slot.effect, name + ".chords");
			if (!given.contains("parameters"))
				continue;
			const Json& parameters = given.at("parameters");
			const processors::BuiltinInfo* info = processors::findMidiEffect(slot.effect);
			if (!parameters.is_object())
				throw std::invalid_argument(name + ".parameters must be an object");
			if (parameters.empty())
				continue;
			if (info == nullptr)
				throw std::invalid_argument(name + " has no effect, so no parameters");
			for (const auto& [key, value] : parameters.items())
			{
				const std::string& wanted = key;
				const auto parameter = std::find_if(info->parameters.begin(), info->parameters.end(),
					[&wanted](const processors::ParameterInfo& p) { return processors::parameterKey(p) == wanted; });
				if (parameter == info->parameters.end())
				{
					std::string message = name;
					message += ": ";
					message += slot.effect;
					message += " has no parameter ";
					message += key;
					throw std::invalid_argument(message);
				}
				std::optional<double> chosen;
				if (value.is_string())
				{
					const std::string text = value.get<std::string>();
					// Options by their names; other parameters as numbers with their units.
					if (parameter->options.empty() ||
						std::find(parameter->options.begin(), parameter->options.end(), text) !=
							parameter->options.end())
						chosen = processors::textToValue(*parameter, text);
				}
				else if (value.is_number())
				{
					const double amount = value.get<double>();
					if (amount >= parameter->minimum && amount <= parameter->maximum &&
						(!parameter->stepped || amount == std::round(amount)))
						chosen = amount;
				}
				if (!chosen)
				{
					std::string names;
					for (const std::string& option : parameter->options)
						names += (names.empty() ? "" : ", ") + option;
					std::string message = name;
					message += ".parameters.";
					message += key;
					message += " must be ";
					message += parameter->stepped ? "a whole number from " : "from ";
					message += number(parameter->minimum);
					message += " to ";
					message += number(parameter->maximum);
					if (!names.empty())
					{
						message += " or one of ";
						message += names;
					}
					throw std::invalid_argument(message);
				}
				slot.parameters[parameter->id] = *chosen;
			}
		}
		return rack;
	}

	namespace
	{
		// The track list's layout, of files from before #491 none.
		void readTrackLayout(Project& project, const Json& json)
		{
			project.trackLayout = trackLayoutFromJson(json.value("trackLayout", Json::object()));
			// Only the project's tracks and busses have heights, only lanes of tracks with lanes, and only folders
			// fold: a hand-edited file's others are left out (#991).
			std::map<ObjectId, double>& heights = project.trackLayout.heights;
			for (auto height = heights.begin(); height != heights.end();)
				height = project.trackById.count(height->first) != 0 || isBus(project, height->first)
					? std::next(height)
					: heights.erase(height);
			auto& laneHeights = project.trackLayout.laneHeights;
			for (auto lanes = laneHeights.begin(); lanes != laneHeights.end();)
				if (const auto track = project.trackById.find(lanes->first);
					track != project.trackById.end() && hasLanes(track->second.type))
					++lanes;
				else
					lanes = laneHeights.erase(lanes);
			std::vector<ObjectId>& folded = project.trackLayout.folded;
			folded.erase(std::remove_if(folded.begin(), folded.end(),
							 [&project](ObjectId id)
							 {
								 const auto track = project.trackById.find(id);
								 return track == project.trackById.end() || track->second.type != TrackType::Folder;
							 }),
				folded.end());
		}

		void readSavedConfigurations(Project& project, const Json& json)
		{
			project.workspaces = workspacesFromJson(json.value("workspaces", Json::object()));   // before #163: none
			project.exportQueue = exportQueueFromJson(json.value("exportQueue", Json::array())); // before #115: empty
			project.lastExport = lastExportFromJson(json.value("lastExport", Json()), project.sampleRate);
			// Files from before #542 have no mixer snapshots.
			project.mixerSnapshots = mixerSnapshotsFromJson(json.value("mixerSnapshots", Json::array()));
			layeredFromJson(project, json.value("layered", Json::array())); // before #1854: none, after the tracks
			modulatorsFromJson(project, json.value("modulators", Json::array())); // before #187: none, after them too
		}

		// Drops the side-chain sources of hosted instruments and channel strips that are gone, have no audio or would
		// make a loop. A built-in instrument or an empty slot has none, and neither has the strip of a channel without
		// audio.
		void cleanSideChainSources(Project& project, std::vector<std::string>* warnings)
		{
			const auto clean =
				[&](ObjectId owner, const std::string& name, std::vector<SideChainSource>& sources, uint32_t inputs)
			{
				sources.erase(std::remove_if(sources.begin(), sources.end(),
								  [&project, owner, inputs](const SideChainSource& source)
								  {
									  const auto found = project.channels.find(source.channel);
									  return source.input >= inputs || found == project.channels.end() ||
										  found->second.format == ChannelFormat::None ||
										  routingLoops(project, source.channel, owner);
								  }),
					sources.end());
				for (SideChainSource& source : sources)
					source.level = levelFromJson(source.level, project.maxVolume,
						name + " " + std::to_string(owner) + " side-chain level", warnings);
			};
			constexpr auto stripInputs = static_cast<uint32_t>(g_stripSideChains.size());
			for (Bus& bus : project.busses)
				clean(bus.id, "bus", bus.stripSideChain, stripInputs);
			for (auto& [id, channel] : project.channels)
			{
				if (channel.instrument.empty() || processors::findBuiltin(channel.instrument) != nullptr ||
					!isPluginId(channel.instrument))
					channel.clearInstrumentSideChain();
				if (channel.format == ChannelFormat::None)
					channel.stripSideChain.clear();
				clean(id, "channel", channel.instrumentSideChain, g_maxSideChainInputs);
				clean(id, "channel", channel.stripSideChain, stripInputs);
			}
		}

		// Only a route to a plugin's side-chain input has one (#74); a hand-edited one of another route is left out.
		void cleanSideChainInputs(Project& project)
		{
			for (auto& [id, channel] : project.channels)
			{
				const bool audio = channel.format != ChannelFormat::None;
				for (Send& send : channel.sends)
					if (!audio || !isSideChainDestination(project, send.destination, send.sideChainInput))
						send.sideChainInput = 0;
				DirectRouting& routing = channel.directRouting;
				for (size_t slot = 0; slot < g_maxDirectRoutes; ++slot)
					if (!audio ||
						!isSideChainDestination(project, slot == 0 ? channel.output : routing.destinations[slot - 1],
							routing.sideChainInputs[slot]))
						routing.sideChainInputs[slot] = 0;
			}
		}

		void disconnectBadOutputs(Project& project)
		{
			// A hand-edited output of a channel with audio may go to an object that isn't there or can't take it. One
			// to a group/effect child may feed back through its parent. Disconnect it before checking the sends and
			// recording inputs, so a file cannot introduce a cycle through the mapped edge. So may an output to a
			// plugin's side-chain input (#74).
			for (auto& [id, channel] : project.channels)
			{
				const uint32_t input = channel.directRouting.sideChainInputs[0];
				if (channel.format != ChannelFormat::None && !isOutputDestination(project, channel.output, input))
					channel.output = 0;
				const auto child = std::find_if(project.busses.begin(), project.busses.end(),
					[output = channel.output](const Bus& bus) { return bus.id == output; });
				const bool mapped = child != project.busses.end() && project.channels.count(child->parent) != 0;
				const bool sideChain =
					channel.format != ChannelFormat::None && isSideChainDestination(project, channel.output, input);
				if ((mapped || sideChain) && routingLoops(project, id, channel.output))
					channel.output = 0;
			}
		}

		void cleanDirectRouting(Project& project, std::vector<std::string>* warnings)
		{
			// Direct routes to channels that aren't there or can't take them, and those that would close a loop, lose
			// their destination and go off; a slot that repeats an earlier slot's destination is dropped, keeping the
			// first; unless summing, the first slot plays again.
			for (auto& [id, channel] : project.channels)
			{
				if (channel.format == ChannelFormat::None)
					continue;
				for (size_t slot = 1; slot < g_maxDirectRoutes; ++slot)
				{
					ObjectId& destination = channel.directRouting.destinations[slot - 1];
					if (destination != 0 &&
						!isOutputDestination(project, destination, channel.directRouting.sideChainInputs[slot]))
						destination = 0;
					if (destination == 0 || routingLoops(project, id, destination))
					{
						destination = 0;
						channel.directRouting.actives &= static_cast<uint8_t>(~(1u << slot));
					}
				}
				std::map<std::pair<ObjectId, uint32_t>, size_t> seen;
				for (size_t slot = 0; slot < g_maxDirectRoutes; ++slot)
				{
					const ObjectId destination =
						slot == 0 ? channel.output : channel.directRouting.destinations[slot - 1];
					if (destination == 0)
						continue;
					const std::pair target{destination, channel.directRouting.sideChainInputs[slot]};
					if (const auto earlier = seen.find(target); earlier != seen.end())
					{
						channel.directRouting.destinations[slot - 1] = 0;
						channel.directRouting.actives &= static_cast<uint8_t>(~(1u << slot));
						if (warnings != nullptr)
							warnings->push_back("direct routing slot " + std::to_string(slot + 1) + " of channel " +
								std::to_string(id) + " was dropped: slot " + std::to_string(earlier->second) +
								" already uses destination " + std::to_string(destination));
						continue;
					}
					seen[target] = slot + 1;
				}
				normalizeDirectRouting(channel.directRouting);
			}
		}

		// A MIDI part's note as toJson(Note) writes it.
		Note noteFromJson(const Json& n, ObjectId part)
		{
			Note note;
			note.id = n.at("id").get<ObjectId>();
			note.position = n.at("position").get<time::Ticks>();
			note.length = n.at("length").get<time::Ticks>();
			// Checked as the DAWproject import does: drum maps and the editors take a pitch as an index (#882).
			const std::string noteName = "note " + std::to_string(note.id) + " of MIDI part " + std::to_string(part);
			note.pitch = static_cast<uint8_t>(checkedNumber(n.at("pitch"), 0.0, 127.0, noteName + " pitch"));
			note.velocity = velocityFrom(n.at("velocity"));
			note.channel = static_cast<uint8_t>(checkedNumber(n.at("channel"), 0.0, 15.0, noteName + " channel"));
			if (n.contains("releaseVelocity")) // projects saved before #137 don't have it
				note.releaseVelocity =
					static_cast<uint16_t>(std::lround(n.at("releaseVelocity").get<double>() * g_maxVelocity));
			if (n.contains("origin"))
				note.origin = QuantizeOrigin{
					timingFrom(n.at("origin").at("original")), timingFrom(n.at("origin").at("quantized"))};
			note.probability = std::clamp(n.value("probability", 1.0), 0.0, 1.0);
			note.velocityVariance = std::clamp(n.value("velocityVariance", 0.0), -1.0, 1.0);
			note.voice = static_cast<int8_t>(std::clamp(n.value("voice", -1), -1, 3));
			note.mute = n.value("mute", false);
			note.articulations = n.value("articulations", std::vector<std::string>()); // before #175 none
			// Only the note's own attributes, each once, as note.add and note.set take them (#1684, #1762).
			note.mutedArticulations = n.value("mutedArticulations", std::vector<std::string>());
			note.mutedArticulations = mutedArticulationsFrom(Json::object(), note, noteName);
			note.expressions = expressionsFromJson(n.value("expressions", Json::array()), noteName + " expressions",
				std::numeric_limits<time::Ticks>::max(), true);
			note.releaseLength = std::max<time::Ticks>(n.value("releaseLength", time::Ticks{0}), 0);
			if (n.contains("lyric")) // projects from before #1860 have none
				note.lyric = lyricFromJson(n.at("lyric"), noteName + " lyric");
			return note;
		}

		// The channels a mixer view locks to a side of its fader section; files from before #542 have none.
		std::vector<ObjectId> lockedIdsFromJson(const Json& view, const char* key)
		{
			std::vector<ObjectId> result;
			if (const auto found = view.find(key); found != view.end() && found->is_array())
				for (const Json& id : *found)
					if (id.is_number_unsigned())
						result.push_back(id.get<ObjectId>());
			return result;
		}

		// A track as projectFromJson reads it, without its place in the project.
		Track trackFromJson(const Json& item)
		{
			Track track;
			track.id = item.at("id").get<ObjectId>();
			const auto type = trackTypeFromName(item.at("type").get<std::string>());
			if (!type)
				throw std::invalid_argument("unknown track type " + item.at("type").dump());
			track.type = *type;
			track.name = item.at("name").get<std::string>();
			track.color = colorFrom(item.at("color"));
			track.timeBase = timeBaseFromName(item.at("timeBase").get<std::string>());
			track.parent = item.at("parent").get<ObjectId>();
			track.channel = item.at("channel").get<ObjectId>();
			// Files from before disabled tracks have every track enabled; only some types can be disabled.
			track.enabled = !canDisable(track.type) || item.value("enabled", true);
			track.picture = item.value("picture", std::string());               // files from before #106 have none
			track.drumMap = item.value("drumMap", ObjectId{0});                 // and before #129 none
			track.articulationMap = item.value("articulationMap", ObjectId{0}); // and before #175 none
			// Before #1838 the name list was gmNames, before #1493 No Names.
			track.nameList = item.value("nameList", std::string(item.value("gmNames", false) ? "gm" : "none"));
			if (track.nameList != "none" && track.nameList != "gm" && track.nameList != "pads" &&
				track.nameList != "device")
				throw std::invalid_argument("unknown name list " + track.nameList);
			// The pitchbend lane's semitones grid (#737), files from before it have the defaults.
			track.pitchbendGrid = pitchbendGridFromJson(item, track.id);
			// Files from before #737 have none.
			track.dynamicsMapping = midi::changedDynamicsMapping({}, item.value("dynamicsMapping", Json::object()));
			track.groupEditing = track.type == TrackType::Folder && item.value("groupEditing", false); // #1579
			track.lock = canLock(track.type) && item.value("lock", false); // #729, #2859, #2929
			track.showClickPatterns =
				track.type == TrackType::Signature && item.value("showClickPatterns", false); // #101
			// Video tracks (#198); files from before them have the defaults.
			track.showThumbnails = track.type != TrackType::Video || item.value("showThumbnails", true);
			track.showFrameNumbers = track.type == TrackType::Video && item.value("showFrameNumbers", false);
			track.writeAutomation = track.channel != 0 && item.value("writeAutomation", false); // #122
			track.trimAutomation = track.channel != 0 && item.value("trimAutomation", false);
			// Folders without a group channel (#2726).
			track.mute = track.type == TrackType::Folder && track.channel == 0 && item.value("mute", false);
			track.solo = track.type == TrackType::Folder && track.channel == 0 && item.value("solo", false);
			track.patternEvents = (track.type == TrackType::Midi || track.type == TrackType::Instrument) &&
				item.value("eventType", std::string("midiPart")) == "pattern"; // and #1122 MIDI parts
			// Files from before tracks had extensions (#185) have none.
			if (const Json extension = item.value("extension", Json(nullptr));
				track.type == TrackType::Audio && extension.is_object())
				track.extension = {extension.value("plugin", std::string()), extension.value("name", std::string())};
			if (hasLanes(track.type)) // files from before #3371 solo none
				track.soloLanes = soloLanesFromJson(item.value("soloLanes", Json::array()));
			if (track.type == TrackType::Audio) // files from before #3373 have none
				track.recordFolder = item.value("recordFolder", std::string());
			// Files from before #195 have no quick controls.
			if (const Json quickControls = item.value("quickControls", Json::array()); quickControls.is_array())
				for (size_t slot = 0; slot < track.quickControls.size() && slot < quickControls.size(); ++slot)
				{
					track.quickControls[slot] = quickControlTargetFromJson(quickControls.at(slot));
					if (const Json& entry = quickControls.at(slot);
						track.quickControls[slot] && entry.contains("track") && entry.at("track").is_number_unsigned())
						track.quickControlTracks[slot] = entry.at("track").get<ObjectId>();
				}
			if (const Json frozen = item.value("frozen", Json()); !frozen.is_null()) // and before #116 none
			{
				track.frozen = Freeze{frozen.at("path").get<std::string>(), frozen.at("sampleRate").get<double>(),
					frozen.at("channels").get<int>(), frozen.at("length").get<time::Samples>(),
					frozen.value("inserts", true), // and before #760 with them
					frozen.value("strip", false)};
				if ((track.type != TrackType::Audio && !hostsInstrument(track.type)) ||
					(!track.frozen->inserts && !hostsInstrument(track.type)) || !(track.frozen->sampleRate > 0.0) ||
					track.frozen->channels < 1 || track.frozen->length < 0)
					throw std::invalid_argument("track " + std::to_string(track.id) + " can't be frozen like that");
			}
			if (const Json autoFades = item.value("autoFades", Json()); !autoFades.is_null())
				track.autoFades = autoFadesFromJson(autoFades);
			if (track.type == TrackType::Ruler)
			{
				track.timeFormat = item.at("timeFormat").get<std::string>();
				if (std::find(g_rulerTimeFormats.begin(), g_rulerTimeFormats.end(), track.timeFormat) ==
					g_rulerTimeFormats.end())
					throw std::invalid_argument("unknown ruler time format " + track.timeFormat);
				// Files from before #447 have no time offset.
				track.timeOffset = std::max<int64_t>(0, item.value("timeOffset", int64_t{0}));
				track.timeOffsetOn = item.value("timeOffsetOn", false);
			}
			// Files from before #165 have no versions; a track with only its first one keeps none of its own.
			if (const Json versions = item.value("versions", Json::array());
				hasVersions(track.type) && !versions.empty())
			{
				for (const Json& version : versions)
				{
					TrackVersion read;
					read.id = version.at("id").get<int>();
					read.name = version.at("name").get<std::string>();
					if (read.id < 1 || read.name.empty() ||
						std::any_of(
							track.versions.begin(), track.versions.end(),
							[&read](const TrackVersion& other) { return other.id == read.id; }))
						throw std::invalid_argument(
							"track " + std::to_string(track.id) + " has a version without a name or an ID of its own");
					track.versions.push_back(std::move(read));
				}
				track.activeVersion = item.value("activeVersion", track.versions.front().id);
				if (std::none_of(track.versions.begin(), track.versions.end(),
						[&track](const TrackVersion& version) { return version.id == track.activeVersion; }))
					throw std::invalid_argument("track " + std::to_string(track.id) + " has no active version");
				if (track.versions.size() == 1 && track.versions.front() == TrackVersion())
					track.versions.clear();
			}
			return track;
		}

		// Cue mixes came with #1865; older files have none.
		std::vector<CueMix> cueMixesFromJson(const Json& json)
		{
			std::vector<CueMix> cues;
			for (const Json& item : json.value("cueMixes", Json::array()))
			{
				CueMix cue;
				cue.id = item.at("id").get<ObjectId>();
				const int slot =
					static_cast<int>(checkedInteger(item, "slot", static_cast<int64_t>(g_maxCueMixes), "cue mix"));
				if (slot < 1)
					throw std::invalid_argument("a cue mix's slot must be 1 to " + std::to_string(g_maxCueMixes));
				cue.slot = static_cast<uint8_t>(slot);
				if (std::any_of(
						cues.begin(), cues.end(), [&cue](const CueMix& other) { return other.slot == cue.slot; }))
					throw std::invalid_argument("cue mix slot " + std::to_string(slot) + " is there twice");
				cue.name = item.value("name", "Cue " + std::to_string(slot));
				cue.format = formatFromJson(item);
				if (cue.format == ChannelFormat::None)
					throw std::invalid_argument("a cue mix needs an audio format");
				if (item.contains("ports"))
					cue.ports = item.at("ports").get<std::vector<std::string>>();
				if (!cue.ports.empty() && cue.ports.size() != static_cast<size_t>(channelCount(cue.format)))
					throw std::invalid_argument(
						"cue mix " + std::to_string(slot) + " needs one port per channel of its format");
				cues.push_back(std::move(cue));
			}
			std::sort(cues.begin(), cues.end(), [](const CueMix& a, const CueMix& b) { return a.slot < b.slot; });
			return cues;
		}

		// Cue sends came with #1865; older files have none.
		void readCueSends(const Json& item, Channel& channel, double maxVolume, const std::string& name,
			std::vector<std::string>* warnings)
		{
			if (channel.format == ChannelFormat::None)
				return;
			// Cue sends and their bypass came with #1865 and #191; older files have none.
			channel.cueSendsBypass = item.value("cueSendsBypass", false);
			for (const Json& send : item.value("cueSends", Json::array()))
			{
				const int cue = send.value("cue", 0);
				if (cue < 1 || cue > static_cast<int>(g_maxCueMixes))
					continue;
				CueSend& parsed = channel.cueSends[static_cast<size_t>(cue - 1)];
				parsed.on = send.value("on", false);
				parsed.level = levelFromJson(send.value("level", Json(0.0)), maxVolume,
					name + " cue send " + std::to_string(cue) + " level", warnings);
				parsed.pan = checkedNumber(send.value("pan", Json(0.0)), -1.0, 1.0, name + " cue send pan");
				parsed.preFader = send.value("preFader", false);
				if (send.contains("surround"))
					readPannerSurround(
						send.at("surround"), parsed.surround, name + " cue send " + std::to_string(cue) + " surround");
				if (send.contains("speakerStates"))
					readSpeakerStates(send.at("speakerStates"), parsed.speakers,
						name + " cue send " + std::to_string(cue) + " speakerStates");
				if (send.contains("converter"))
					parsed.converter = formatConverterFromJson(send.at("converter"), parsed.converter,
						name + " cue send " + std::to_string(cue) + " converter");
			}
		}

		void readBusses(Project& project, const Json& json, std::vector<std::string>* warnings)
		{
			// Files from before ports have only the first four.
			for (const Json& item : json.at("busses"))
			{
				project.busses.push_back({item.at("id").get<ObjectId>(), item.at("name").get<std::string>(),
					item.at("direction") == "input" ? BusDirection::Input : BusDirection::Output, formatFromJson(item),
					item.value("ports", std::vector<std::string>()), item.value("parent", ObjectId{0}),
					parentChannelsFromJson(item.value("parentChannels", Json::array())), item.value("mainMix", false),
					levelFromJson(item.value("volume", Json(0.0)), project.maxVolume,
						"bus " + item.at("id").dump() + " volume", warnings),
					sectionsFromJson(item)});
				project.busses.back().writeAutomation = item.value("writeAutomation", false);
				if (item.contains("stripSideChain"))
					project.busses.back().stripSideChain = sideChainFromJson(
						item.at("stripSideChain"), "bus " + std::to_string(project.busses.back().id), "stripSideChain");
				if (item.contains("directRouting"))
					changeHardwareRouting(project.busses.back(), item.at("directRouting"));
				if (const InsertChain chain = insertChain(project, project.busses.back().id)) // none before #2911
				{
					*chain.slots = item.value("slots", std::vector<ObjectId>());
					if (item.contains("preFaderSlots"))
						*chain.preFaderSlots = static_cast<size_t>(checkedInteger(item, "preFaderSlots",
							static_cast<int64_t>(g_maxSlots), "bus " + std::to_string(project.busses.back().id)));
				}
			}
			if (std::count_if(
					project.busses.begin(), project.busses.end(), [](const Bus& bus) { return bus.mainMix; }) > 1)
				throw std::invalid_argument("more than one bus is the main mix");
			keepMainMix(project);
			project.cueMixes = cueMixesFromJson(json);
		}
	}

	namespace
	{
		// Where the clip snaps (reference manual p. 627); none without one, and for one outside the clip.
		std::optional<time::Samples> clipSnapPointFromJson(const Json& item, time::Samples length)
		{
			const Json snap = item.value("snapPoint", Json());
			if (snap.is_null())
				return std::nullopt;
			const auto point = snap.get<time::Samples>();
			return point >= 0 && point < length ? std::optional<time::Samples>(point) : std::nullopt;
		}

		// A clip's offline processing (#141) from the project file; files from before it have none. Processes whose
		// source file isn't in the project or doesn't make a clip of this length, those of a type this version doesn't
		// know, those that aren't sections of the source and those whose settings don't fit it are left out, each
		// with a warning: the clip plays its media as it is.
		void readOfflineProcessing(const Project& project, Clip& clip, const Json& item, time::Samples length,
			std::vector<std::string>* warnings)
		{
			const Json processes = item.value("processes", Json::array());
			if (!processes.is_array() || processes.empty())
				return;
			const auto warn = [&clip, warnings](const std::string& message)
			{
				if (warnings != nullptr)
					warnings->push_back("clip " + std::to_string(clip.id) + ": " + message);
			};
			const auto source = project.media.find(item.value("sourceMedia", ObjectId{0}));
			if (source == project.media.end())
			{
				warn("offline processing was dropped: its source media file is missing");
				return;
			}
			const time::Samples sourceLength = source->second.length;
			for (const Json& process : processes)
			{
				OfflineProcess read;
				try
				{
					read = offlineProcessFromJson(process, sourceLength);
				}
				catch (const std::exception& error)
				{
					warn(std::string("offline process was dropped: ") + error.what());
					continue;
				}
				if (!isOfflineProcessType(read.type))
				{
					warn("offline process " + read.type + " was dropped: unknown type");
					continue;
				}
				const bool insertion = read.type == "insertSilence";
				const auto within = [sourceLength](const OfflinePosition& position)
				{
					return position.frame >= 0.0 && position.frame <= static_cast<double>(sourceLength) &&
						position.offset >= 0.0;
				};
				const auto ordered = [insertion](const OfflinePosition& start, const OfflinePosition& end)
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
				};
				if (!within(read.start) || !within(read.end) || !ordered(read.start, read.end))
				{
					warn("offline process " + read.type + " was dropped: its section is not within the clip");
					continue;
				}
				try
				{
					read.settings = normalizedOfflineSettings(
						read.type, read.settings, source->second.channels, sourceLength, &project);
				}
				catch (const std::exception& error)
				{
					warn("offline process " + read.type + " was dropped: " + error.what());
					continue;
				}
				clip.processes.push_back(std::move(read));
			}
			if (clip.processes.empty())
				return;
			const OfflineMediaMap media = offlineMedia(project, clip.processes);
			if (!OfflineFrames(clip.processes, sourceLength, source->second.sampleRate, &media).fits(length))
			{
				clip.processes.clear();
				warn("offline processing was dropped: with its source media file " + std::to_string(source->first) +
					" of " + std::to_string(sourceLength) + " frames, it doesn't make the clip's " +
					std::to_string(length));
				return;
			}
			clip.sourceMedia = source->first;
		}

		// The highest id of any object in the project, offline processes included; without a counter, ids continue
		// after it.
		ObjectId highestId(const Project& project)
		{
			ObjectId highest = 0;
			const auto see = [&highest](ObjectId id) { highest = std::max(highest, id); };
			for (const Bus& bus : project.busses)
				see(bus.id);
			for (const CueMix& cue : project.cueMixes)
				see(cue.id);
			for (const auto& [id, track] : project.trackById)
				see(id);
			for (const auto& [id, channel] : project.channels)
				see(id);
			for (const auto& [id, slot] : project.slots)
				see(id);
			for (const auto& [id, media] : project.media)
				see(id);
			for (const auto& [id, clip] : project.clips)
			{
				see(id);
				for (const OfflineProcess& process : clip.processes)
					see(process.id);
			}
			for (const auto& [id, folder] : project.poolFolders)
				see(id);
			// The events and parts of the inactive track versions too.
			forEveryEventAndPart(
				project,
				[&see](const AudioEvent& event, bool)
				{
					see(event.id);
					see(event.front);
				},
				[&see](const AudioPart& part, bool) { see(part.id); },
				[&see](const MidiPart& part, bool)
				{
					see(part.id);
					for (const auto* notes : {&part.notes, &part.hiddenNotes})
						for (const auto& [noteId, note] : *notes)
							see(noteId);
					for (const auto* controllers : {&part.controllers, &part.hiddenControllers})
						for (const auto& [controllerId, controller] : *controllers)
							see(controllerId);
				});
			for (const auto& [id, marker] : project.markers)
				see(id);
			for (const auto& [id, event] : project.videoEvents)
				see(id);
			for (const auto& [id, group] : project.linkGroups)
				see(id);
			for (const auto& [id, map] : project.drumMaps)
				see(id);
			for (const auto& [id, map] : project.articulationMaps)
				see(id);
			for (const auto& [id, pattern] : project.patterns)
				see(id);
			for (const auto& [id, lane] : project.automation)
			{
				see(id);
				for (const auto& [pointId, point] : lane.points)
					see(pointId);
				for (const auto& [pointId, point] : lane.trim)
					see(pointId);
			}
			for (const AdmObject& object : project.adm.objects)
				see(object.id);
			for (const ArrangerEvent& event : project.arranger.events)
				see(event.id);
			for (const ArrangerChain& chain : project.arranger.chains)
				see(chain.id);
			for (const TransposeEvent& event : project.transpose.events)
				see(event.id);
			for (const std::vector<ChordEvent>* events : {&project.chords.events, &project.chords.scales})
				for (const ChordEvent& event : *events)
					see(event.id);
			return highest;
		}
	}

	namespace
	{
		// Files from before video tracks (#198) have no videoEvents.
		void readVideoEvents(Project& project, const Json& json)
		{
			for (const Json& item : json.value("videoEvents", Json::array()))
			{
				VideoEvent event;
				event.id = item.at("id").get<ObjectId>();
				event.track = item.at("track").get<ObjectId>();
				if (project.trackById.count(event.track) == 0 ||
					project.trackById.at(event.track).type != TrackType::Video)
					throw std::invalid_argument(
						"video event " + std::to_string(event.id) + " on a track that is not a video track");
				const time::TimeBase timeBase = project.trackById.at(event.track).timeBase;
				event.position = {timeBase, item.at("position").get<int64_t>()};
				event.end = {timeBase, item.at("end").get<int64_t>()};
				event.media = item.at("media").get<ObjectId>();
				event.offset = item.value("offset", 0);
				event.lock = item.value("lock", false);
				const std::string name = "video event " + std::to_string(event.id);
				if (event.position.value < 0 || event.end.value <= event.position.value ||
					event.end.value > longestPosition(project, timeBase))
					throw std::invalid_argument(
						name + " must have a position and an end at least one sample after it, within the project");
				const auto media = project.media.find(event.media);
				if (media == project.media.end())
					throw std::invalid_argument(name + " plays no media file");
				if (!media->second.video)
					throw std::invalid_argument(name + " plays a media file without a video stream");
				if (event.offset < 0 || event.offset >= media->second.video->frames)
					throw std::invalid_argument(name + " starts outside the video's frames");
				project.videoEvents[event.id] = event;
			}
		}

		// The Channel Panner submenu's choice a file stores (reference manual pp. 831-833): files from before it have
		// the panner the routing gives, and a name this build doesn't know is a warning.
		ChannelPanner channelPannerFromFile(
			const Json& item, const std::string& name, std::vector<std::string>* warnings)
		{
			const Json stored = item.value("channelPanner", Json());
			if (!stored.is_string())
				return ChannelPanner::Panner;
			const std::optional<ChannelPanner> choice = channelPannerFromName(stored.get<std::string>());
			if (choice.has_value())
				return *choice;
			if (warnings != nullptr)
				warnings->push_back(name + " channelPanner: no panner named \"" + stored.get<std::string>() + "\"");
			return ChannelPanner::Panner;
		}
	}

	namespace
	{
		// The modules of a project's input transformer, its own or a track's. A module whose rules can't be read, such
		// as ones that transpose to a scale that the user has removed or renamed or that only another computer has, is
		// left out with a warning, so that the project keeps everything else.
		midi::InputTransformerModules readInputTransformerModules(
			Json json, const std::string& name, std::vector<std::string>* warnings)
		{
			if (json.is_array())
				for (Json& module : json)
					try
					{
						midi::inputTransformerModulesFromJson(Json::array({module}), {});
					}
					catch (const std::invalid_argument& error)
					{
						module = Json::object();
						if (warnings != nullptr)
							warnings->push_back(
								name + ": an input transformer module was left out: " + std::string(error.what()));
					}
			return midi::inputTransformerModulesFromJson(json, {});
		}

		midi::InputTransformer readInputTransformer(
			Json json, const std::string& name, std::vector<std::string>* warnings)
		{
			midi::InputTransformerModules modules;
			if (json.is_object() && json.contains("modules"))
			{
				modules = readInputTransformerModules(json.at("modules"), name, warnings);
				json.erase("modules");
			}
			return midi::inputTransformerFromJson(json, {midi::InputTransformerMode::Off, modules});
		}
	}

	Project projectFromJson(const Json& json, std::vector<std::string>* warnings)
	{
		Project project;
		project.name = json.at("name").get<std::string>();
		project.sampleRate = json.at("sampleRate").get<double>();
		if (project.sampleRate < g_lowestSampleRate || project.sampleRate > g_highestSampleRate)
			throw std::invalid_argument("the sample rate must be from " +
				std::to_string(static_cast<int>(g_lowestSampleRate)) + " to " +
				std::to_string(static_cast<int>(g_highestSampleRate)) + " Hz");
		project.tempo = tempoFromJson(json.at("tempo"));
		// Files from before tempo modes (#155) follow their tempo changes, if they have any.
		project.tempoTrackActive = json.value("tempoTrackActive", project.tempo.points().size() > 1);
		if (project.tempoTrackActive)
			project.otherTempo = time::TempoMap(json.value("fixedTempo", project.tempo.points().front().bpm));
		else
			project.otherTempo = json.contains("tempoTrack") ? tempoFromJson(json.at("tempoTrack")) : project.tempo;
		// Files from before #3374 have no visible tempo limits.
		setTempoLimits(project, json.value("tempoLimits", Json::object()));
		std::vector<time::SignatureChange> signatures;
		for (const Json& change : json.at("signatures"))
			signatures.push_back({change.at("bar").get<int64_t>(),
				{change.at("numerator").get<int>(), change.at("denominator").get<int>()},
				metronome::clickPatternFromJson(change.value("clickPattern", Json::array()))});
		project.signatures = time::SignatureMap(signatures);
		// Files from before fades have none of them.
		project.autoFades = autoFadesFromJson(json.value("autoFades", Json::object()));
		// Files from before #178 have no project input transformer.
		if (json.contains("inputTransformer"))
			project.inputTransformer = readInputTransformerModules(json.at("inputTransformer"), "project", warnings);
		// Files from before pan laws and maximum volumes have the defaults.
		const std::string panLaw = json.value("panLaw", panLawName(PanLaw::Minus3));
		if (const std::optional<PanLaw> law = panLawFromName(panLaw))
			project.panLaw = *law;
		else
			throw std::invalid_argument("unknown pan law " + panLaw);
		project.maxVolume = json.value("maxVolume", 6.0);
		if (project.maxVolume != 6.0 && project.maxVolume != 12.0)
			throw std::invalid_argument("maxVolume must be 6 or 12");
		if (json.contains("colors")) // files from before #94 have the factory colors
			project.colors = colorsFromJson(json.at("colors"));
		// Files from before the project setup have its defaults.
		project.setup = projectSetupFromJson(json);

		readBusses(project, json, warnings);
		// Tracks come from top to bottom, folders before what they contain.
		for (const Json& item : json.at("tracks"))
		{
			const Track track = trackFromJson(item);
			(track.parent == 0 ? project.tracks : project.trackById.at(track.parent).children).push_back(track.id);
			project.trackById[track.id] = track;
		}
		for (const Json& item : json.at("channels"))
		{
			const auto id = item.at("id").get<ObjectId>();
			const std::string name = "channel " + std::to_string(id);
			// Files from before instruments and channel volume have none.
			Channel channel{id, item.at("track").get<ObjectId>(), formatFromJson(item),
				item.at("input").get<ObjectId>(), item.at("output").get<ObjectId>(),
				item.value("instrument", std::string()),
				levelFromJson(item.value("volume", Json(0.0)), project.maxVolume, name + " volume", warnings),
				checkedNumber(item.value("pan", Json(0.0)), -1.0, 1.0, name + " pan")};
			// Files from before single input channels have none.
			if (const Json single = item.value("inputChannel", Json()); single.is_number_integer())
				channel.inputChannel = single.get<int>();
			channel.inputChannel = singleInputChannel(project, channel);
			// Files from before the combined panner and pan bypass have the defaults.
			channel.panner =
				item.value("panner", "balance") == "combined" ? StereoPanner::Combined : StereoPanner::Balance;
			channel.panLeft = checkedNumber(item.value("panLeft", Json(-1.0)), -1.0, 1.0, name + " panLeft");
			channel.panRight = checkedNumber(item.value("panRight", Json(1.0)), -1.0, 1.0, name + " panRight");
			channel.panBypass = item.value("panBypass", false);
			// Files from before the Channel Panner submenu have the panner the routing gives.
			channel.channelPanner = channelPannerFromFile(item, name, warnings);
			for (const auto& [key, value] :
				{std::pair{"midiVolume", &channel.midiVolume}, std::pair{"midiPan", &channel.midiPan}})
				if (const Json stored = item.value(key, Json()); !stored.is_null())
					*value = static_cast<int>(checkedNumber(stored, 0.0, 127.0, name + " " + key));
			// Only MIDI tracks and external instruments have patches, as channel.set requires. Files from before
			// patches have none.
			const auto track = project.trackById.find(channel.track);
			if (track != project.trackById.end() &&
				(track->second.type == TrackType::Midi ||
					(hostsInstrument(track->second.type) && externalInstrumentName(channel.instrument).has_value())))
			{
				if (const Json stored = item.value("program", Json()); !stored.is_null())
					channel.program = static_cast<int>(checkedNumber(stored, 0.0, 127.0, name + " program"));
				if (const Json stored = item.value("bank", Json()); !stored.is_null())
					channel.bank = static_cast<int>(checkedNumber(stored, 0.0, g_maxBank, name + " bank"));
			}
			// Files from before the MIDI channel have Any.
			if (const Json stored = item.value("midiChannel", Json()); !stored.is_null())
				channel.midiChannel = static_cast<int>(checkedNumber(stored, 0.0, 15.0, name + " midiChannel"));
			channel.device = item.value("device", std::string());
			if (track != project.trackById.end() && track->second.type == TrackType::Midi)
				channel.midiPort = item.value("midiPort", std::string());
			// An instrument this build doesn't have, e.g. in a file from a newer one, or one on a track that doesn't
			// play instruments: the channel plays none. A plugin instrument id is kept as it is, though (#73): the
			// engine hosts it in a slot of its own, and an id whose plugin it can't make ends as a failed slot, which
			// isn't retried until the instrument changes.
			if ((!processors::isInstrument(channel.instrument) && !isPluginId(channel.instrument)) ||
				track == project.trackById.end() || !hostsInstrument(track->second.type))
				channel.instrument.clear();
			// Files from before instrument parameters have none.
			channel.instrumentParameters = instrumentParametersFromJson(
				item.value("instrumentParameters", Json::array()), channel.instrument, name);
			if (item.contains("instrumentSideChainEnabled"))
				channel.instrumentSideChainEnabled = item.at("instrumentSideChainEnabled").get<bool>();
			if (item.contains("instrumentSideChain"))
				channel.instrumentSideChain =
					sideChainFromJson(item.at("instrumentSideChain"), name, "instrumentSideChain");
			if (item.contains("stripSideChain"))
				channel.stripSideChain = sideChainFromJson(item.at("stripSideChain"), name, "stripSideChain");
			if (const Json output = item.value("instrumentOutput", Json()); output.is_object())
				channel.instrumentOutput = {output.value("channel", ObjectId{0}), output.value("output", 0U)};
			channel.instrumentState = instrumentStateFromJson(item, channel.instrument, name, "instrumentState");
			// Only the sampler plays a sample; files from before sampler tracks have none. Checked once the clips are
			// read.
			channel.sample = channel.instrument == "sampler" ? item.value("sample", ObjectId{0}) : 0;
			// Files from before activation and A/B settings have an active instrument and A alone.
			channel.instrumentActive = item.value("instrumentActive", true);
			channel.instrumentBypass =
				item.value("instrumentBypass", false) && externalInstrumentName(channel.instrument).has_value();
			channel.settingsB = !channel.instrument.empty() && item.value("settingsB", false);
			channel.otherParameters.reset();
			if (const Json other = item.value("otherParameters", Json());
				!channel.instrument.empty() && !other.is_null())
				channel.otherParameters = instrumentParametersFromJson(other, channel.instrument, name);
			channel.otherInstrumentState =
				instrumentStateFromJson(item, channel.instrument, name, "otherInstrumentState");
			if (isPluginId(channel.instrument) && processors::findBuiltin(channel.instrument) == nullptr)
			{
				if (channel.otherInstrumentState && !channel.otherParameters)
				{
					channel.otherParameters.emplace();
				}
				else if (!channel.otherInstrumentState)
				{
					channel.settingsB = false;
					channel.otherParameters.reset();
				}
			}
			// Only the drum machine has pads (#182); their clips too are checked once the clips are read.
			channel.pads.clear();
			if (channel.instrument == "drumMachine")
				for (const Json& pad : item.value("pads", Json::array()))
				{
					const int note = pad.value("pad", -1);
					const int sound = pad.value("sound", -1);
					const std::string color = pad.value("color", std::string());
					if (note >= 0 && note < processors::g_drumPads)
						channel.pads[note] = {pad.value("name", std::string()), pad.value("sample", ObjectId{0}),
							sound >= 0 && sound < processors::g_drumPads ? sound : -1,
							isColor(color) ? color : std::string()};
				}
			// Audio, MIDI and instrument tracks and VCA faders have the buttons; files from before them have them off.
			// MIDI input other than none is all MIDI inputs, also in files from before it.
			const TrackType type = track != project.trackById.end() ? track->second.type : TrackType::Folder;
			const bool midi = type == TrackType::Midi || type == TrackType::Instrument;
			const bool buttons = type == TrackType::Audio || midi || type == TrackType::Vca;
			// A VCA channel has a fader and its buttons, but no audio, routing or pan, as channel.set keeps it, and
			// so no sends or slots: a hand-edited entry's are left out, as the DAWproject import leaves out another
			// application's (#867).
			if (type == TrackType::Vca)
			{
				channel.format = ChannelFormat::None;
				channel.input = 0;
				channel.output = 0;
				channel.pan = 0.0;
				channel.panner = StereoPanner::Balance;
				channel.panLeft = -1.0;
				channel.panRight = 1.0;
				channel.panBypass = false;
			}
			channel.monitor = buttons && item.value("monitor", false);
			channel.recordEnable = buttons && item.value("recordEnable", false);
			const std::string midiInput = item.value("midiInput", std::string());
			channel.midiInput =
				midi && (midiInput == "none" || midiInput == "chordPads" || midiInput.find("/in/") != std::string::npos)
				? midiInput
				: "all";
			channel.latencyCompensation = midi && item.value("latencyCompensation", true);
			if (type == TrackType::Audio || midi) // files from before the track delay (#2930) have none
				channel.delay = std::clamp(item.value("delay", 0.0), -g_maxTrackDelay, g_maxTrackDelay);
			channel.mute = item.value("mute", false); // files from before mute and solo have neither
			channel.solo = item.value("solo", false);
			channel.soloDefeat = item.value("soloDefeat", false); // files from before #109 have neither
			channel.listen =
				(channel.format != ChannelFormat::None || type == TrackType::Vca) && item.value("listen", false);
			if (type != TrackType::Vca)
				channel.slots = item.value("slots", std::vector<ObjectId>()); // files from before #282 have none
			// Files from before the pre-/post-fader divider have every slot before the fader.
			if (item.contains("preFaderSlots"))
				channel.preFaderSlots =
					static_cast<size_t>(checkedInteger(item, "preFaderSlots", static_cast<int64_t>(g_maxSlots), name));
			channel.notes = item.value("notes", std::string()); // files from before #89 have none
			channel.sections = sectionsFromJson(item);          // files from before #107 have them off
			// Files from before #134 have no modifiers, nor do tracks other than MIDI and instrument tracks.
			if (midi && item.contains("modifiers"))
				channel.modifiers = modifiersFromJson(item.at("modifiers"));
			// Files from before #1513 have no note expression setup.
			if (midi && item.contains("noteExpression"))
				channel.noteExpression = noteExpressionFromJson(item.at("noteExpression"), {}, true);
			// Files from before #135 have no MIDI inserts and sends.
			if (midi && item.contains("midiInserts"))
				channel.midiInserts = effectRackFromJson(item.at("midiInserts"), {}, false);
			if (midi && item.contains("midiSends"))
			{
				channel.midiSends = effectRackFromJson(item.at("midiSends"), {}, true);
				// Files from before #1350 can give a send without an effect an output, which channel.set refuses.
				for (midi::EffectSlot& slot : channel.midiSends.slots)
					if (slot.effect.empty())
					{
						slot.output = 0;
						slot.port.clear();
					}
			}
			// Files from before #178 have no input transformers.
			if (midi && item.contains("inputTransformer"))
				channel.inputTransformer = readInputTransformer(item.at("inputTransformer"), name, warnings);
			// Files from before #108 have no sends; destinations are checked once every channel is there.
			const Json sends =
				channel.format != ChannelFormat::None ? item.value("sends", Json::array()) : Json::array();
			for (size_t s = 0; s < std::min(sends.size(), g_maxSends); ++s)
			{
				const Json& send = sends[s];
				channel.sends[s] = {send.value("destination", ObjectId{0}), send.value("on", false),
					levelFromJson(send.value("level", Json(0.0)), project.maxVolume,
						name + " send " + std::to_string(s + 1) + " level", warnings),
					send.value("preFader", false)};
				readSendPanning(channel.sends[s], send);
				channel.sends[s].sideChainInput = sideChainInputFromJson(send);
			}
			linkSendPannersLikeTheFile(channel.sends, sends.size());
			readCueSends(item, channel, project.maxVolume, name, warnings);
			// Files from before direct routing have the main output alone.
			if (channel.format != ChannelFormat::None && item.contains("directRouting") &&
				item.at("directRouting").is_object())
			{
				const Json& routing = item.at("directRouting");
				channel.directRouting = {};
				channel.directRouting.actives = 0;
				channel.directRouting.summing = routing.value("summing", false);
				const Json routes = routing.value("routes", Json::array());
				if (routes.is_array())
					for (size_t slot = 0; slot < std::min(routes.size(), g_maxDirectRoutes); ++slot)
					{
						const Json& route = routes[slot];
						if (!route.is_object())
							continue;
						if (slot > 0)
							channel.directRouting.destinations[slot - 1] = route.value("destination", ObjectId{0});
						channel.directRouting.sideChainInputs[slot] = sideChainInputFromJson(route);
						const ObjectId destination =
							slot == 0 ? channel.output : channel.directRouting.destinations[slot - 1];
						if (route.value("active", false) && destination != 0)
							channel.directRouting.actives |= static_cast<uint8_t>(1u << slot);
					}
				normalizeDirectRouting(channel.directRouting);
			}
			project.channels[id] = std::move(channel);
		}
		// Group/effect parents are known only after the channels have been read.
		for (const Bus& bus : project.busses)
			if (const std::string problem = busProblem(project, bus); !problem.empty())
				throw std::invalid_argument("bus " + std::to_string(bus.id) + ": " + problem);
		// Every slot is in the list of its channel, which has audio, or top-level bus, once, and none lists more than
		// it may. A VCA channel's go with its list.
		for (const Json& item : json.value("slots", Json::array()))
		{
			Slot slot = slotFromJson(item);
			const auto channel = project.channels.find(slot.channel);
			if (channel != project.channels.end())
				if (const auto track = project.trackById.find(channel->second.track);
					track != project.trackById.end() && track->second.type == TrackType::Vca)
					continue;
			if (!insertChain(project, slot.channel))
				throw std::invalid_argument(
					"slot " + std::to_string(slot.id) + " is on no channel with audio or top-level bus");
			const ObjectId id = slot.id;
			if (!project.slots.emplace(id, std::move(slot)).second)
				throw std::invalid_argument("slot " + std::to_string(id) + " is there twice");
		}
		size_t listed = 0;
		const auto checkSlots = [&project, &listed](
									const std::string& name, ObjectId id, const std::vector<ObjectId>& slots)
		{
			if (slots.size() > g_maxSlots)
				throw std::invalid_argument(name + " has more than " + std::to_string(g_maxSlots) + " slots");
			for (auto slot = slots.begin(); slot != slots.end(); ++slot)
			{
				const auto found = project.slots.find(*slot);
				if (found == project.slots.end() || found->second.channel != id ||
					std::find(slots.begin(), slot, *slot) != slot)
					throw std::invalid_argument(name + " lists slot " + std::to_string(*slot) + " that isn't its own");
			}
			listed += slots.size();
		};
		for (const auto& [id, channel] : project.channels)
			checkSlots("channel " + std::to_string(id), id, channel.slots);
		for (const Bus& bus : project.busses)
			checkSlots("bus " + std::to_string(bus.id), bus.id, bus.slots);
		if (listed != project.slots.size())
			throw std::invalid_argument("a slot is in no channel's or bus's list");
		// The drum maps, whose sounds' instrument outputs count in the loop checks too, aren't read yet, so no route
		// goes for one of those: with a route it would close a loop with, the sound doesn't play (compile).
		cleanSideChainInputs(project);
		disconnectBadOutputs(project);
		// Sends to channels that aren't there or can't take them, and those that would close a loop, lose their
		// destination.
		for (auto& [id, channel] : project.channels)
			for (Send& send : channel.sends)
			{
				const ObjectId destination = std::exchange(send.destination, 0);
				if (isRouteDestination(project, destination, send.sideChainInput) &&
					!routingLoops(project, id, destination))
					send.destination = destination;
			}
		cleanDirectRouting(project, warnings);
		// So does an audio track's input, which a hand-edited entry may point anywhere (reference manual pp. 472-473),
		// once the sends are as they stay: an input whose audio would come back would close a loop in the graph.
		for (auto& [id, channel] : project.channels)
			if (!isInputSource(project, channel.input) || routingLoops(project, channel.input, id))
				channel.input = 0;
		// A slot's split output to a channel that isn't there or isn't mono, or that would close a loop through the
		// routing, goes off, like a send's destination.
		for (auto& [id, slot] : project.slots)
		{
			const auto left = project.channels.find(slot.splitLeft);
			const auto right = project.channels.find(slot.splitRight);
			const bool ok = slot.splitLeft != 0 && slot.splitRight != 0 && !isBus(project, slot.channel) &&
				left != project.channels.end() && right != project.channels.end() &&
				left->second.format == ChannelFormat::Mono && right->second.format == ChannelFormat::Mono &&
				!routingLoops(project, slot.channel, slot.splitLeft) &&
				!routingLoops(project, slot.channel, slot.splitRight);
			if (!ok)
			{
				slot.splitLeft = 0;
				slot.splitRight = 0;
			}
			// Side-chain sources from channels that aren't there or can't carry audio, or that would close a loop go
			// (#74), like a send's destination.
			std::vector<SideChainSource>& sources = slot.sideChain;
			const ObjectId slotId = id;
			sources.erase(std::remove_if(sources.begin(), sources.end(),
							  [&project, slotId](const SideChainSource& source)
							  {
								  const auto found = project.channels.find(source.channel);
								  return found == project.channels.end() ||
									  found->second.format == ChannelFormat::None ||
									  routingLoops(project, source.channel, slotId);
							  }),
				sources.end());
			for (SideChainSource& source : sources)
				source.level = levelFromJson(
					source.level, project.maxVolume, "slot " + std::to_string(id) + " side-chain level", warnings);
		}
		// A return plays another instrument's output only without an instrument of its own, and only one that is there
		// and that its audio doesn't come back to (#73).
		for (auto& [id, channel] : project.channels)
		{
			const InstrumentOutput output = std::exchange(channel.instrumentOutput, {});
			const auto source = project.channels.find(output.channel);
			const auto hosts = [&project](const Channel& each, bool rack)
			{
				const auto track = project.trackById.find(each.track);
				return track != project.trackById.end() &&
					(rack ? track->second.type == TrackType::RackInstrument : hostsInstrument(track->second.type));
			};
			if (source != project.channels.end() && output.channel != id && channel.instrument.empty() &&
				hosts(channel, true) && hosts(source->second, false) && source->second.instrumentOutput.channel == 0 &&
				!routingLoops(project, output.channel, id))
				channel.instrumentOutput = output;
		}
		cleanSideChainSources(project, warnings);
		for (const Json& item : json.at("media"))
		{
			const auto id = item.at("id").get<ObjectId>();
			project.media[id] = {id, item.at("path").get<std::string>(), item.at("sampleRate").get<double>(),
				item.at("channels").get<int>(), item.at("length").get<time::Samples>(), std::nullopt};
			if (const Json& video = item.value("video", Json()); !video.is_null()) // files from before #198 have none
			{
				try
				{
					project.media[id].video = videoStreamFromJson(video);
				}
				catch (const std::invalid_argument&)
				{
					// A video stream that doesn't parse is left out, as an unknown setting is.
					project.media[id].video.reset();
				}
			}
		}
		for (const Json& item : json.at("clips"))
		{
			const auto id = item.at("id").get<ObjectId>();
			// Files from before regions (#140) have none; regions that aren't sections of the clip's media file are
			// left out, and the others go by start, as clip.addRegion keeps them.
			const auto media = project.media.find(item.at("media").get<ObjectId>());
			const time::Samples length = media != project.media.end() ? media->second.length : 0;
			std::vector<ClipRegion> regions;
			for (const Json& region : item.value("regions", Json::array()))
			{
				ClipRegion read{region.at("id").get<ObjectId>(), region.value("name", std::string()),
					region.at("start").get<time::Samples>(), region.at("end").get<time::Samples>()};
				if (read.start >= 0 && read.start < read.end && read.end <= length)
					regions.push_back(std::move(read));
			}
			std::sort(regions.begin(), regions.end(), [](const ClipRegion& a, const ClipRegion& b)
				{ return std::tie(a.start, a.id) < std::tie(b.start, b.id); });
			// Files from before hitpoints (#143) have none; hitpoints before the clip's start, values out of range
			// and a second hitpoint at a position are left out.
			std::vector<Hitpoint> hitpoints;
			for (const Json& hitpoint : item.value("hitpoints", Json::array()))
			{
				const Hitpoint read{hitpoint.at("position").get<time::Samples>(), hitpoint.value("peak", 0.0),
					std::clamp(hitpoint.value("intensity", 0.0), 0.0, 1.0), hitpoint.value("locked", false),
					hitpoint.value("disabled", false)};
				if (read.position >= 0 && std::isfinite(read.peak))
					hitpoints.push_back(read);
			}
			std::sort(hitpoints.begin(), hitpoints.end(),
				[](const Hitpoint& a, const Hitpoint& b) { return a.position < b.position; });
			hitpoints.erase(std::unique(hitpoints.begin(), hitpoints.end(),
								[](const Hitpoint& a, const Hitpoint& b) { return a.position == b.position; }),
				hitpoints.end());
			const Json filter = item.value("hitpointFilter", Json::object());
			std::optional<midi::NoteValue> beats;
			if (!filter.contains("beats") || !filter.at("beats").is_string() ||
				!parseHitpointBeats(filter.at("beats").get<std::string>(), beats))
				beats.reset();
			const HitpointFilter hitpointFilter{
				std::clamp(filter.value("threshold", g_minHitpointThreshold), g_minHitpointThreshold, 0.0),
				std::clamp(filter.value("intensity", 0.0), 0.0, 1.0),
				std::max<time::Samples>(0, filter.value("minimumLength", time::Samples{0})), beats,
				std::clamp(filter.value("beatsTolerance", 25.0), 1.0, 50.0)};
			const std::optional<time::Samples> snapPoint = clipSnapPointFromJson(item, length);
			project.clips[id] = {id, item.at("name").get<std::string>(), item.at("media").get<ObjectId>(),
				fadeFromJson(item.value("fadeIn", Json::object())), fadeFromJson(item.value("fadeOut", Json::object())),
				item.value("folder", ObjectId{0}), snapPoint, std::move(regions), std::move(hitpoints), hitpointFilter,
				clipWarpFromJson(item.value("warp", Json::object())), 0, std::vector<OfflineProcess>(),
				item.value("trash", false), item.value("fadedIn", false), item.value("fadedOut", false),
				pitchSegmentsFromJson(item.value("pitchSegments", Json::array()), length),
				item.value("pitchBypass", false)};
			readOfflineProcessing(project, project.clips.at(id), item, length, warnings);
		}
		// A sampler or a drum pad whose clip isn't in the pool plays nothing.
		for (auto& [id, channel] : project.channels)
			forEveryInstrumentClip(channel,
				[&project](ObjectId& clip)
				{
					if (project.clips.count(clip) == 0)
						clip = 0;
				});
		// Files from before the pool's folders have none. Folders inside folders that aren't there go to the top, and
		// of each loop of folders inside each other the first one; clips in folders that aren't there go to the
		// Audio folder.
		for (const Json& item : json.value("poolFolders", Json::array()))
		{
			const auto id = item.at("id").get<ObjectId>();
			project.poolFolders[id] = {id, item.at("name").get<std::string>(), item.value("parent", ObjectId{0})};
		}
		for (auto& [id, folder] : project.poolFolders)
			if (project.poolFolders.count(folder.parent) == 0)
				folder.parent = 0;
		// Every parent is there now, so a folder is in a loop if its parents lead back to it. One that is only inside
		// a loop keeps its place once the loop is broken.
		const auto inLoop = [&project](ObjectId id)
		{
			ObjectId folder = project.poolFolders.at(id).parent;
			for (size_t steps = 0; folder != 0 && folder != id && steps < project.poolFolders.size(); ++steps)
				folder = project.poolFolders.at(folder).parent;
			return folder == id;
		};
		for (auto& [id, folder] : project.poolFolders)
			if (inLoop(id))
				folder.parent = 0;
		for (auto& [id, clip] : project.clips)
			if (project.poolFolders.count(clip.folder) == 0)
				clip.folder = 0;
		const auto base = [&project](ObjectId track) { return project.trackById.at(track).timeBase; };
		const auto readAudioEvent = [&base](const Json& item)
		{
			AudioEvent event;
			event.id = item.at("id").get<ObjectId>();
			event.track = item.at("track").get<ObjectId>();
			event.position = {base(event.track), item.at("position").get<int64_t>()};
			event.clip = item.at("clip").get<ObjectId>();
			event.name = item.value("name", std::string()); // files from before #1313 have only their clip's
			event.offset = item.at("offset").get<time::Samples>();
			event.length = item.at("length").get<time::Samples>();
			event.volume = item.value("volume", 0.0); // files from before event volume and mute
			event.mute = item.value("mute", false);
			event.lock = item.value("lock", false); // files from before #85 have neither lock nor shared copies
			event.invertPhase = item.value("invertPhase", false); // files from before #2178 aren't inverted
			event.fadeIn = fadeFromJson(item.value("fadeIn", Json::object()));
			event.fadeOut = fadeFromJson(item.value("fadeOut", Json::object()));
			event.crossfade = crossfadeFromJson(item.value("crossfade", Json()));
			if (const Json snapPoint = item.value("snapPoint", Json()); !snapPoint.is_null()) // files from before #87
				event.snapPoint = snapPoint.get<time::Samples>();
			event.color = eventColorFrom(item);
			event.volumeCurve = volumeCurveFromJson(item.value("volumeCurve", Json::array())); // files from before #139
			event.part = item.value("part", ObjectId{0});    // files from before #471 have no audio parts
			event.lane = std::max(0, item.value("lane", 0)); // files from before #98 have no lanes
			event.front = item.value("front", ObjectId{0});  // nor from before #99 a stack order
			event.rank = item.value("rank", int64_t{0});     // nor from before #1281 ranks of a split's pieces
			// nor from before #1368 a root key and Global Transpose
			event.rootKey = rootKeyFromName(item.value("rootKey", std::string())).value_or(-1);
			event.independent = item.value("globalTranspose", std::string("follow")) == "independent";
			event.transpose = std::clamp(item.value("transpose", 0), -24, 24); // nor from before #1555 a Transpose
			event.group = item.value("group", ObjectId{0});                    // nor from before #2908 groups
			if (const auto origin = item.find("quantizeOrigin"); origin != item.end()) // files from before #145
				event.quantizeOrigin = EventQuantizeOrigin{
					eventTimingFrom(origin->at("original"), event), eventTimingFrom(origin->at("quantized"), event)};
			if (const auto origin = item.find("sliceOrigin"); origin != item.end()) // files from before #1579
			{
				event.sliceOrigin = SliceOrigin{eventTimingFrom(origin->at("timing"), event), std::nullopt,
					fadeFromJson(origin->value("fadeOut", Json::object()))};
				if (const Json snap = origin->value("snapPoint", Json()); !snap.is_null())
					event.sliceOrigin->snapPoint = snap.get<time::Samples>();
			}
			event.slicedFrom = item.value("slicedFrom", ObjectId{0});
			return event;
		};
		for (const Json& item : json.at("audioEvents"))
			project.audioEvents.insert_or_assign(item.at("id").get<ObjectId>(), readAudioEvent(item));
		const auto readAudioPart = [&base](const Json& item)
		{
			AudioPart part;
			part.id = item.at("id").get<ObjectId>();
			part.track = item.at("track").get<ObjectId>();
			part.name = item.at("name").get<std::string>();
			part.position = {base(part.track), item.at("position").get<int64_t>()};
			part.length = item.at("length").get<int64_t>();
			part.mute = item.value("mute", false);
			part.lock = item.value("lock", false);
			part.color = eventColorFrom(item);
			part.lane = std::max(0, item.value("lane", 0));
			part.shared = item.value("shared", ObjectId{0});
			part.group = item.value("group", ObjectId{0}); // files from before #2908 have no groups
			return part;
		};
		for (const Json& item : json.value("audioParts", Json::array()))
		{
			const AudioPart part = readAudioPart(item);
			project.audioParts[part.id] = part;
		}
		// An event in a part that isn't there, or on another track, is an event of its own.
		for (auto& [id, event] : project.audioEvents)
			if (const auto part = project.audioParts.find(event.part);
				part == project.audioParts.end() || part->second.track != event.track)
				event.part = 0;
		const auto readMidiPart = [&base](const Json& item)
		{
			MidiPart part;
			part.id = item.at("id").get<ObjectId>();
			part.track = item.at("track").get<ObjectId>();
			part.name = item.at("name").get<std::string>();
			part.position = {base(part.track), item.at("position").get<int64_t>()};
			part.length = item.at("length").get<int64_t>();
			part.mute = item.value("mute", false);
			part.lock = item.value("lock", false);
			part.shared = item.value("shared", ObjectId{0});
			part.group = item.value("group", ObjectId{0}); // files from before #2908 have no groups
			part.color = eventColorFrom(item);
			part.lane = std::max(0, item.value("lane", 0));
			// Files from before #134 have neither.
			part.transpose = static_cast<int>(checkedNumber(item.value("transpose", Json(0)), -127.0, 127.0,
				"MIDI part " + std::to_string(part.id) + " transpose"));
			part.velocity = static_cast<int>(checkedNumber(
				item.value("velocity", Json(0)), -127.0, 127.0, "MIDI part " + std::to_string(part.id) + " velocity"));
			// Files from before #168 have neither.
			part.rootKey = rootKeyFromName(item.value("rootKey", std::string())).value_or(-1);
			part.independent = item.value("globalTranspose", std::string("follow")) == "independent";
			part.pattern = item.value("pattern", ObjectId{0});                // files from before #181 have none
			part.patternOffset = item.value("patternOffset", time::Ticks{0}); // nor from before #1040
			part.fromHitpoints = item.value("fromHitpoints", false);
			part.fromPitchSegments = item.value("fromPitchSegments", false);
			const auto readNotes = [&part](const Json& from, std::map<ObjectId, Note>& into)
			{
				for (const Json& n : from)
				{
					Note note = noteFromJson(n, part.id);
					into[note.id] = std::move(note);
				}
			};
			const auto readControllers = [](const Json& from, std::map<ObjectId, Controller>& into)
			{
				for (const Json& c : from)
				{
					Controller controller = controllerFromJson(c);
					controller.id = c.at("id").get<ObjectId>();
					controller.position = c.at("position").get<time::Ticks>();
					into[controller.id] = std::move(controller);
				}
			};
			readNotes(item.at("notes"), part.notes);
			readControllers(item.at("controllers"), part.controllers);
			// Files from before #2958 have neither.
			readNotes(item.value("hiddenNotes", Json::array()), part.hiddenNotes);
			readControllers(item.value("hiddenControllers", Json::array()), part.hiddenControllers);
			return part;
		};
		for (const Json& item : json.at("midiParts"))
		{
			MidiPart part = readMidiPart(item);
			const ObjectId id = part.id;
			project.midiParts[id] = std::move(part);
		}
		// What the inactive track versions hold (#165): only on their own track, and audio events only in their
		// version's parts.
		for (const Json& item : json.value("versionContents", Json::array()))
		{
			const auto trackId = item.at("track").get<ObjectId>();
			const auto found = project.trackById.find(trackId);
			const int id = item.at("version").get<int>();
			const std::string name = "version " + std::to_string(id) + " of track " + std::to_string(trackId);
			if (found == project.trackById.end())
				throw std::invalid_argument(name + " isn't there");
			Track& track = found->second;
			const auto version = std::find_if(track.versions.begin(), track.versions.end(),
				[id](const TrackVersion& other) { return other.id == id; });
			if (version == track.versions.end() || id == track.activeVersion)
				throw std::invalid_argument(name + " isn't an inactive version");
			const auto check = [&name, trackId](ObjectId on)
			{
				if (on != trackId)
					throw std::invalid_argument(name + " holds what is on another track");
			};
			for (const Json& part : item.value("audioParts", Json::array()))
			{
				version->audioParts.push_back(readAudioPart(part));
				check(version->audioParts.back().track);
			}
			for (const Json& event : item.value("audioEvents", Json::array()))
			{
				AudioEvent read = readAudioEvent(event);
				check(read.track);
				if (std::none_of(version->audioParts.begin(), version->audioParts.end(),
						[&read](const AudioPart& part) { return part.id == read.part; }))
					read.part = 0;
				if (project.clips.count(read.clip) == 0)
					throw std::invalid_argument(name + " has an audio event without a clip");
				version->audioEvents.push_back(std::move(read));
			}
			for (const Json& part : item.value("midiParts", Json::array()))
			{
				version->midiParts.push_back(readMidiPart(part));
				check(version->midiParts.back().track);
			}
		}
		cutAtLongest(project); // so that a position plus a length can't overflow (#1906)
		// Files from before marker tracks have markers without a track, type and number: position markers in ticks.
		for (const Json& item : json.at("markers"))
		{
			Marker marker;
			marker.id = item.at("id").get<ObjectId>();
			marker.track = item.value("track", ObjectId{0});
			const std::string typeName = item.value("type", std::string("position"));
			const auto type = markerTypeFromName(typeName);
			if (!type)
				throw std::invalid_argument("unknown marker type " + typeName);
			marker.type = *type;
			marker.number = item.value("number", 0); // 0: numbered below
			const time::TimeBase timeBase = marker.track == 0 ? time::TimeBase::Musical : base(marker.track);
			marker.position = {timeBase, item.at("position").get<int64_t>()};
			marker.end = marker.type == MarkerType::Cycle ? time::Position{timeBase, item.at("end").get<int64_t>()}
														  : marker.position;
			marker.name = item.at("name").get<std::string>();
			marker.color = colorFrom(item.at("color"));
			project.markers[marker.id] = marker;
		}
		readVideoEvents(project, json);
		project.activeMarkerTrack = json.value("activeMarkerTrack", ObjectId{0});
		arrangerFromJson(project, json.value("arranger", Json::object())); // files from before #167 have none
		project.rootKey = rootKeyFromName(json.value("rootKey", std::string())).value_or(-1); // and before #168
		transposeFromJson(project, json.value("transpose", Json::object()));
		chordFromJson(project, json.value("chords", Json::object()));        // files from before #173 have none
		chordPadsFromJson(project, json.value("chordPads", Json::object())); // and before #174
		for (const Json& item : json.value("automation", Json::array()))
		{
			std::optional<AutomationLane> read = automationLaneFromJson(project, item, warnings);
			if (!read)
				continue;
			AutomationLane lane = std::move(*read);
			// Step curves have steps with whole values, as automationPoint.add makes them; files from before #621 and
			// other applications' may have ramps there.
			if (hasStepCurve(project, lane))
				for (auto& [pointId, point] : lane.points)
				{
					point.shape = AutomationShape::Step;
					point.value = std::round(point.value);
					point.curve = 0.0;
				}
			const ObjectId id = lane.id;
			project.automation[id] = std::move(lane);
		}
		// Files from before link groups (#110) have none. A channel stays in its first group; channels that are gone
		// and controllers that aren't VCA faders, control another group already or would control themselves are left
		// out, and so are groups without channels, which older builds left behind. A group that loses its VCA fader
		// links the volume again, as with linkGroup.set.
		for (const Json& item : json.value("linkGroups", Json::array()))
		{
			LinkGroup group = linkGroupFromJson(item);
			std::vector<ObjectId> channels;
			for (const ObjectId channel : group.channels)
				if (project.channels.count(channel) != 0 && linkGroupOf(project, channel) == nullptr &&
					std::find(channels.begin(), channels.end(), channel) == channels.end())
					channels.push_back(channel);
			if (channels.empty())
				continue;
			group.channels = std::move(channels);
			const auto vca = project.channels.find(group.vca);
			if (group.vca != 0 &&
				(vca == project.channels.end() || project.trackById.at(vca->second.track).type != TrackType::Vca ||
					controlledBy(project, group.vca) != nullptr))
			{
				group.vca = 0;
				group.volume = true;
			}
			group.volume = group.volume && group.vca == 0;
			project.linkGroups[group.id] = std::move(group);
		}
		dropLinkGroupLoops(project);
		for (const Json& item : json.value("drumMaps", Json::array()))
		{
			DrumMap map = drumMapFromJson(item, midi::emptyDrumMap());
			// Files from before the score settings (#1838): the settings their sounds' names say.
			for (const Json& sound : item.value("sounds", Json::array()))
				if (!sound.contains("instrumentType"))
					midi::setDrumScore(map, sound.at("pitch").get<int>());
			project.drumMaps[map.id] = map;
		}
		for (auto& [id, track] : project.trackById)
			if (project.drumMaps.count(track.drumMap) == 0 ||
				(track.type != TrackType::Midi && track.type != TrackType::Instrument))
				track.drumMap = 0;
		for (const Json& item : json.value("articulationMaps", Json::array())) // files from before #175 have none
		{
			const ArticulationMap map = midi::articulationMapFromJson(item, midi::newArticulationMap());
			project.articulationMaps[map.id] = map;
		}
		for (auto& [id, track] : project.trackById)
			if (project.articulationMaps.count(track.articulationMap) == 0 ||
				(track.type != TrackType::Midi && track.type != TrackType::Instrument))
				track.articulationMap = 0;
		// Files from before #181 have no patterns. A pattern stays while a MIDI or instrument track of its own is there
		// or an event plays it: in files from before #1040, events on other tracks (Duplicate Track, a pattern event
		// moved or copied there) can play it after its track was removed, until the next edit gives them copies on
		// their tracks (midi::adoptPatterns). An event of a pattern that isn't there is an ordinary part.
		std::set<ObjectId> played;
		for (const auto& [id, part] : project.midiParts)
			played.insert(part.pattern);
		for (const Json& item : json.value("patterns", Json::array()))
		{
			Pattern pattern;
			// The mode first, so that switching to it doesn't clear the lanes.
			pattern.mode = item.value("mode", std::string("drum")) == "drum" ? PatternMode::Drum : PatternMode::Poly;
			pattern = midi::patternFromJson(item, pattern);
			const auto track = project.trackById.find(pattern.track);
			if (played.count(pattern.id) != 0 ||
				(track != project.trackById.end() &&
					(track->second.type == TrackType::Midi || track->second.type == TrackType::Instrument)))
				project.patterns[pattern.id] = std::move(pattern);
		}
		for (auto& [id, part] : project.midiParts)
			if (project.patterns.count(part.pattern) == 0)
				part.pattern = 0;
		project.virginTerritory = json.value("virginTerritory", false); // files from before #124 have none
		// Files from before #189 have none.
		project.adm = admStructureFromJson(json.value("adm", Json::object()), project, warnings);
		// Files from before #123 have none: the defaults.
		project.automationSettings = automationSettingsFrom(json.value("automationSettings", Json::object()));
		// Files from before #2502 have none: the defaults, MIDI part and Replace 1.
		project.ccAutomation = ccAutomationSettingsFrom(json.value("ccAutomation", Json::object()));
		// Files from before #2933 have no names of the plugin instruments.
		if (const auto names = json.find("instrumentNames"); names != json.end() && names->is_object())
			for (const auto& [plugin, name] : names->items())
				if (name.is_string())
					project.instrumentNames[plugin] = name.get<std::string>();
		// Track presets that keep both, and projects, have none.
		if (const Json keeps = json.value("presetKeeps", Json()); keeps == "channel" || keeps == "patch")
			project.presetKeeps = keeps.get<std::string>();
		// Files from before quantizing have neither.
		if (json.contains("quantize"))
			project.quantize = midi::quantizeSettingsFromJson(json.at("quantize"));
		project.autoQuantize = json.value("autoQuantize", false);
		// Files from before #770 have none. Only a name: quantize.get checks that the preset has the settings.
		if (const auto preset = json.find("quantizePreset"); preset != json.end() && preset->is_string())
			project.quantizePreset = preset->get<std::string>();
		project.snap = snapSettingsFrom(json.value("snap", Json::object()), SnapSettings(), true); // before #87: none
		project.nudge =
			nudgeSettingsFrom(json.value("nudge", Json::object()), NudgeSettings(), true); // before #2206: none
		// Files from before project previews' start have none, and start from a middle section.
		if (const auto transport = json.find("transport"); transport != json.end())
			project.transport = transportStateFrom(*transport);
		if (const auto start = json.find("previewStart"); start != json.end() && start->is_number_integer())
			project.previewStart = std::clamp(start->get<time::Samples>(), time::Samples{0}, time::g_maxPosition);
		const Json mixers = json.value("mixers", Json::object()); // files from before #106 have none
		const auto zoom = [](const Json& view, const char* key)   // before #542: none
		{ return std::clamp(view.value(key, g_mixerZoomDefault), 1, g_mixerZoomSteps); };
		for (const auto& [name, view] : mixers.items())
			project.mixers[name] = {view.value("hidden", std::vector<ObjectId>()),
				view.value("hiddenTypes", std::vector<std::string>()), zoom(view, "channelWidth"),
				zoom(view, "sectionHeight"),
				std::clamp(view.value("channelCount", 0), 0, g_mixerMaxChannelCount), // before #542: none
				lockedIdsFromJson(view, "lockedLeft"), lockedIdsFromJson(view, "lockedRight"),
				name != "lower" && view.value("linked", false)}; // before #542: none; the lower zone is never linked
		// Files from before #166 have none.
		project.trackVisibility = trackVisibilityFromJson(json.value("trackVisibility", Json::object()));
		readTrackLayout(project, json);
		readSavedConfigurations(project, json);
		// A file's track visibility is checked as trackVisibility.set checks it, and hidden folders hide
		// the tracks inside them (#906).
		sanitizeTrackVisibility(project);
		// Files from before the metronome have none; values that aren't valid keep their defaults.
		if (const auto found = json.find("metronome"); found != json.end())
			metronome::apply(project.metronome, *found, false);

		// Without a counter, ids continue after the highest one.
		const ObjectId highest = highestId(project);
		// Lua's integers are signed. Reject files whose ids (or next allocation) would silently become negative in
		// scripts, and check before highest + 1 can overflow. Reserve the last signed integer for the counter.
		const auto luaLimit = static_cast<ObjectId>(std::numeric_limits<int64_t>::max());
		const ObjectId nextId = json.value("nextId", ObjectId{0});
		if (highest >= luaLimit || nextId > luaLimit)
			throw std::overflow_error("project object ids exceed Lua's integer range");
		project.nextId = std::max(nextId, highest + 1);
		for (auto& [id, clip] : project.clips)
		{
			std::set<ObjectId> used;
			for (OfflineProcess& process : clip.processes)
				if (process.id == 0 || !used.insert(process.id).second)
					process.id = project.newId();
		}
		for (ArrangerChain& chain : project.arranger.chains)
			if (chain.id == 0)
				chain.id = project.newId();
		if (!json.contains("drumMaps")) // files from before #129 get the GM Map, as new projects do
		{
			DrumMap gm = midi::gmDrumMap();
			gm.id = project.newId();
			project.drumMaps[gm.id] = std::move(gm);
		}
		placeOldMarkers(project);
		return project;
	}
}
