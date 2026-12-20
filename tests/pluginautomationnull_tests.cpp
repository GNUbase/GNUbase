// SPDX-License-Identifier: GPL-3.0-or-later
// Plugin automation interpolation (#70): a linear automation segment reaches a VST3 plugin as breakpoints, which the
// plugin interpolates linearly, while other formats get sampled values; both render the same ramp within tolerance.
#include "engine/audio/automation.h"
#include "engine/document/document.h"
#include "engine/graph/graph.h"
#include "engine/plugins/pluginslot.h"
#include "plugin/extensions.h"
#include "plugin/plugin.h"
#include "pluginhost/clap/clapformat.h"
#include "pluginhost/formats.h"
#include "pluginhost/vst3/vst3format.h"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#ifndef GNUBASE_TEST_PLUGINS_DIR
#define GNUBASE_TEST_PLUGINS_DIR "plugins"
#endif

using namespace gnubase;
using namespace gnubase::engine;

namespace
{
	constexpr double g_sampleRate = 48000.0;
	constexpr uint32_t g_blockFrames = 100;
	constexpr uint32_t g_gain = 1; // test:gain, in dB for CLAP and normalized for VST3
	constexpr double g_gainMinimum = -60.0;
	constexpr double g_gainMaximum = 12.0;
	constexpr ObjectId g_slotId = 7;

	class TestHost final : public plugin::Host
	{
	public:
		void requestRestart() override {}
		void requestProcess() override {}
		void requestCallback() override {}
		void* extension(std::string_view /*id*/) override { return nullptr; }
	};

	std::string testPlugin(const std::string& format, const std::string& name, const std::string& extension)
	{
		return (std::filesystem::path(GNUBASE_TEST_PLUGINS_DIR) / format / ("gnubase-test-" + name + extension))
			.string();
	}

	std::unique_ptr<plugin::Plugin> loadPlugin(pluginhost::Format& format, const std::string& path, plugin::Host& host)
	{
		std::unique_ptr<plugin::Factory> factory = format.load(path);
		REQUIRE(factory != nullptr);
		REQUIRE(factory->count() > 0);
		std::unique_ptr<plugin::Plugin> plugin = factory->create(factory->descriptor(0).id, host);
		REQUIRE(plugin != nullptr);
		REQUIRE(plugin->init());
		return plugin;
	}

	// The value of the Gain parameter for a gain in dB: CLAP's range is dB, VST3's is normalized 0 to 1.
	double pluginGain(const plugin::ParamInfo& info, double decibels)
	{
		const bool normalized = info.minimum >= -1e-9 && info.maximum <= 1.0 + 1e-9;
		if (!normalized)
			return decibels;
		return (decibels - g_gainMinimum) / (g_gainMaximum - g_gainMinimum);
	}

	plugin::ParamInfo gainInfo(plugin::Plugin& plugin)
	{
		auto* params = plugin::extension<plugin::Params>(plugin);
		REQUIRE(params != nullptr);
		for (uint32_t i = 0; i < params->paramCount(); ++i)
		{
			plugin::ParamInfo info;
			if (params->paramInfo(i, info) && info.id == g_gain)
				return info;
		}
		throw std::logic_error("the plugin has no Gain parameter");
	}
}

TEST_CASE(
	"interpolating plugin lanes send breakpoints while other plugin lanes sample curves every 32 frames", "[unit]")
{
	using Kind = PlayedLane::Kind;
	using Shape = AutomationShape;
	using Type = graph::ProcessEvent::Type;
	const auto play = [](const PlayedLane& played, uint32_t frames)
	{
		AutomationPlayer player;
		auto automation = std::make_unique<ChannelAutomation>();
		automation->lanes.push_back(played);
		player.setAutomation(std::move(automation));
		graph::EventBuffer source(graph::g_maxEventsPerBlock);
		graph::EventBuffer fader(graph::g_maxEventsPerBlock);
		graph::EventBuffer plugins(graph::g_maxEventsPerBlock);
		const graph::TransportSegment segment{0, frames, 0};
		const int processor = 0;
		player.play({true, 0, &segment, 1}, {&processor}, {77}, source, fader, plugins);
		std::vector<graph::ProcessEvent> events;
		events.reserve(plugins.size());
		for (const graph::ProcessEvent& event : plugins)
			if (event.type == Type::Parameter)
				events.push_back(event);
		return events;
	};
	const auto offsets = [](const std::vector<graph::ProcessEvent>& events)
	{
		std::vector<uint32_t> result;
		result.reserve(events.size());
		for (const graph::ProcessEvent& event : events)
			result.push_back(event.offset);
		return result;
	};
	const auto lane = [](bool interpolates, std::vector<RenderAutomationPoint> points)
	{
		PlayedLane played{
			{AutomationTargetType::Plugin, 3, 0, 0, 77}, Kind::Plugin, 3, 0.0, 0.0, 1.0, std::move(points)};
		played.interpolates = interpolates;
		return played;
	};
	const std::vector<RenderAutomationPoint> line{{0, 0.0, Shape::Linear, 0.0}, {1000, 1.0, Shape::Linear, 0.0}};
	const auto breakpoints = play(lane(true, line), 100);
	const auto breakpointOffsets = offsets(breakpoints);
	CHECK(std::find(breakpointOffsets.begin(), breakpointOffsets.end(), uint32_t{64}) == breakpointOffsets.end());
	CHECK(std::find(breakpointOffsets.begin(), breakpointOffsets.end(), uint32_t{99}) != breakpointOffsets.end());
	const auto sampledOffsets = offsets(play(lane(false, line), 100));
	CHECK(std::find(sampledOffsets.begin(), sampledOffsets.end(), uint32_t{64}) != sampledOffsets.end());
	CHECK(std::find(sampledOffsets.begin(), sampledOffsets.end(), uint32_t{99}) == sampledOffsets.end());

	const std::vector<RenderAutomationPoint> curve{{0, 0.0, Shape::Curve, 0.5}, {1024, 1.0, Shape::Curve, 0.5}};
	const auto curved = offsets(play(lane(false, curve), 100));
	for (const uint32_t offset : {uint32_t{32}, uint32_t{64}, uint32_t{96}})
		CHECK(std::find(curved.begin(), curved.end(), offset) != curved.end());
	const auto curvedBreakpoints = offsets(play(lane(true, curve), 100));
	for (const uint32_t offset : {uint32_t{32}, uint32_t{64}, uint32_t{96}, uint32_t{99}})
		CHECK(std::find(curvedBreakpoints.begin(), curvedBreakpoints.end(), offset) != curvedBreakpoints.end());

	RenderChannel channel;
	channel.format = ChannelFormat::Stereo;
	RenderSlot slot;
	slot.id = 9;
	slot.plugin = "clap:test";
	RenderPluginParameter parameter;
	parameter.id = 5;
	parameter.interpolates = true;
	slot.parameterInfos.push_back(parameter);
	channel.slots.push_back(slot);
	const std::unique_ptr<ChannelAutomation> compiled = channelAutomation(channel, 6.0);
	const auto found = std::find_if(compiled->lanes.begin(), compiled->lanes.end(), [](const PlayedLane& each)
		{ return each.target == AutomationTarget{AutomationTargetType::Plugin, 5, 0, 0, 9}; });
	REQUIRE(found != compiled->lanes.end());
	CHECK(found->interpolates);
}

TEST_CASE("many curved lanes in one interpolating slot leave half of the event buffer free", "[unit]")
{
	using Shape = AutomationShape;
	constexpr size_t laneCount = 8;
	constexpr uint32_t frames = 4096;
	AutomationPlayer player;
	auto automation = std::make_unique<ChannelAutomation>();
	for (uint32_t parameter = 1; parameter <= laneCount; ++parameter)
	{
		PlayedLane lane{{AutomationTargetType::Plugin, parameter, 0, 0, 77}, PlayedLane::Kind::Plugin, parameter, 0.0,
			0.0, 1.0, {{0, 0.0, Shape::Curve, 0.5}, {frames, 1.0, Shape::Curve, 0.5}}};
		lane.interpolates = true;
		automation->lanes.push_back(std::move(lane));
	}
	player.setAutomation(std::move(automation));
	graph::EventBuffer source(graph::g_maxEventsPerBlock);
	graph::EventBuffer fader(graph::g_maxEventsPerBlock);
	graph::EventBuffer plugins(graph::g_maxEventsPerBlock);
	const graph::TransportSegment segment{0, frames, 0};
	const int processor = 0;
	player.play({true, 0, &segment, 1}, {&processor}, {77}, source, fader, plugins);
	// The 32-frame interior breakpoints stop at half the buffer; only the lanes' unconditional start and end points
	// go past it, so the notes keep their room.
	CHECK(plugins.size() <= (plugins.capacity() / 2) + (laneCount * 3));
	CHECK(plugins.size() < plugins.capacity());
}

TEST_CASE("a hosted plugin instrument's parameters carry interpolation into automation", "[unit]")
{
	Project project = newProject();
	const ObjectId trackId = project.newId();
	const ObjectId channelId = project.newId();
	Track track;
	track.id = trackId;
	track.type = TrackType::Instrument;
	track.name = "Instrument";
	track.channel = channelId;
	project.trackById[trackId] = track;
	project.tracks.push_back(trackId);
	Channel channel;
	channel.id = channelId;
	channel.track = trackId;
	channel.format = ChannelFormat::Stereo;
	channel.instrument = "vst3:synth";
	project.channels[channelId] = channel;
	PluginParameter reported;
	reported.id = 5;
	reported.name = "Volume";
	reported.minimum = -60.0;
	reported.maximum = 0.0;
	reported.defaultValue = -12.0;
	reported.value = -12.0;
	reported.interpolates = true;
	project.pluginParameters[channelId].push_back(reported);

	const std::unique_ptr<const RenderSnapshot> snapshot = compile(project, 1);
	REQUIRE(snapshot != nullptr);
	REQUIRE(snapshot->channels.size() == 1);
	const RenderChannel& rendered = snapshot->channels.at(0);
	if (!rendered.instrumentSlot.has_value())
	{
		FAIL("the rendered instrument slot is missing");
		return;
	}
	const RenderSlot& instrumentSlot = *rendered.instrumentSlot;
	REQUIRE(instrumentSlot.parameterInfos.size() == 1);
	CHECK(instrumentSlot.parameterInfos.front().interpolates);

	const std::unique_ptr<ChannelAutomation> automation = channelAutomation(rendered, 6.0);
	const auto found = std::find_if(automation->lanes.begin(), automation->lanes.end(), [](const PlayedLane& lane)
		{ return lane.target == AutomationTarget{AutomationTargetType::Instrument, 5, 0, 0, 0}; });
	REQUIRE(found != automation->lanes.end());
	CHECK(found->kind == PlayedLane::Kind::Instrument);
	CHECK(found->interpolates);
	CHECK(found->hostedInstrument);
}

TEST_CASE("a hosted plugin instrument's lanes break ramps into breakpoints and curves every 32 frames", "[unit]")
{
	using Shape = AutomationShape;
	const auto play = [](bool interpolates, std::vector<RenderAutomationPoint> points)
	{
		RenderChannel channel;
		channel.format = ChannelFormat::Stereo;
		RenderSlot instrumentSlot;
		instrumentSlot.id = 9;
		instrumentSlot.plugin = "vst3:synth";
		RenderPluginParameter parameter;
		parameter.id = 5;
		parameter.interpolates = interpolates;
		instrumentSlot.parameterInfos.push_back(parameter);
		channel.instrumentSlot = instrumentSlot;
		RenderAutomationLane lane;
		lane.target = {AutomationTargetType::Instrument, 5, 0, 0, 0};
		lane.points = std::move(points);
		channel.automation.push_back(std::move(lane));

		AutomationPlayer player;
		player.setAutomation(channelAutomation(channel, 6.0));
		graph::EventBuffer source(graph::g_maxEventsPerBlock);
		graph::EventBuffer fader(graph::g_maxEventsPerBlock);
		graph::EventBuffer plugins(graph::g_maxEventsPerBlock);
		const graph::TransportSegment segment{0, 100, 0};
		const int processor = 0;
		player.play({true, 0, &segment, 1}, {&processor}, {}, source, fader, plugins);
		std::vector<uint32_t> offsets;
		for (const graph::ProcessEvent& event : source)
			if (event.type == graph::ProcessEvent::Type::Parameter && event.parameter == 5)
				offsets.push_back(event.offset);
		return offsets;
	};
	const std::vector<RenderAutomationPoint> line{{0, 0.0, Shape::Linear, 0.0}, {1000, 1.0, Shape::Linear, 0.0}};
	const auto breakpoints = play(true, line);
	CHECK(std::find(breakpoints.begin(), breakpoints.end(), uint32_t{64}) == breakpoints.end());
	CHECK(std::find(breakpoints.begin(), breakpoints.end(), uint32_t{99}) != breakpoints.end());
	const auto sampled = play(false, line);
	CHECK(std::find(sampled.begin(), sampled.end(), uint32_t{64}) != sampled.end());
	CHECK(std::find(sampled.begin(), sampled.end(), uint32_t{99}) == sampled.end());

	const std::vector<RenderAutomationPoint> curve{{0, 0.0, Shape::Curve, 0.5}, {1024, 1.0, Shape::Curve, 0.5}};
	const auto curved = play(false, curve);
	for (const uint32_t offset : {uint32_t{32}, uint32_t{64}, uint32_t{96}})
		CHECK(std::find(curved.begin(), curved.end(), offset) != curved.end());
}

TEST_CASE("a linear automation segment rendered through VST3 and CLAP test plugins nulls", "[integration]")
{
	TestHost vst3Host;
	TestHost clapHost;
	std::unique_ptr<pluginhost::Format> vst3 = pluginhost::makeVst3Format();
	std::unique_ptr<pluginhost::Format> clap = pluginhost::makeClapFormat();
	std::unique_ptr<plugin::Plugin> vst3Plugin = loadPlugin(*vst3, testPlugin("vst3", "gain", ".vst3"), vst3Host);
	std::unique_ptr<plugin::Plugin> clapPlugin = loadPlugin(*clap, testPlugin("clap", "gain", ".clap"), clapHost);
	auto* vst3Params = plugin::extension<plugin::Params>(*vst3Plugin);
	auto* clapParams = plugin::extension<plugin::Params>(*clapPlugin);
	REQUIRE(vst3Params != nullptr);
	REQUIRE(clapParams != nullptr);
	CHECK(vst3Params->paramChangesInterpolated());
	CHECK(!clapParams->paramChangesInterpolated());

	const plugin::ParamInfo vst3Info = gainInfo(*vst3Plugin);
	const plugin::ParamInfo clapInfo = gainInfo(*clapPlugin);

	// A long linear segment from -12 dB to 0 dB: 64-frame sampled steps stay well within the tolerance of the exact
	// line, while VST3 breakpoints with linear interpolation follow it exactly.
	constexpr int64_t rampFrames = 480000;
	constexpr double startDecibels = -12.0;
	constexpr double endDecibels = 0.0;
	const auto laneFor = [&](const plugin::ParamInfo& info, bool interpolates)
	{
		auto automation = std::make_unique<ChannelAutomation>();
		PlayedLane lane;
		lane.target = {AutomationTargetType::Plugin, g_gain, 0, 0, g_slotId};
		lane.kind = PlayedLane::Kind::Plugin;
		lane.parameter = g_gain;
		lane.staticValue = pluginGain(info, 0.0);
		lane.minimum = info.minimum;
		lane.maximum = info.maximum;
		lane.points = {{0, pluginGain(info, startDecibels), AutomationShape::Linear, 0.0},
			{rampFrames, pluginGain(info, endDecibels), AutomationShape::Linear, 0.0}};
		lane.interpolates = interpolates;
		automation->lanes.push_back(std::move(lane));
		return automation;
	};

	const auto render =
		[&](std::unique_ptr<plugin::Plugin> plugin, const plugin::ParamInfo& info, bool interpolates, uint32_t frames)
	{
		auto slot = std::make_shared<plugins::PluginSlot>(std::move(plugin), g_slotId);
		REQUIRE(slot->activate(g_sampleRate, g_blockFrames));
		const auto parameters = slot->parameters();
		REQUIRE(!parameters.empty());
		CHECK(parameters.front().interpolates == interpolates);

		AutomationPlayer player;
		player.setAutomation(laneFor(info, interpolates));
		std::vector<float> output;
		output.reserve(frames);
		std::array<std::vector<float>, 2> audio{std::vector<float>(g_blockFrames), std::vector<float>(g_blockFrames)};
		std::array<float*, 2> buffers{audio[0].data(), audio[1].data()};
		const std::vector<const void*> processors{slot.get()};
		const std::vector<ObjectId> slots{g_slotId};
		for (uint32_t rendered = 0; rendered < frames; rendered += g_blockFrames)
		{
			const uint32_t block = std::min(g_blockFrames, frames - rendered);
			const graph::TransportSegment segment{0, block, static_cast<int64_t>(rendered)};
			const graph::TransportBlock transport{true, static_cast<int64_t>(rendered), &segment, 1};
			graph::EventBuffer source(graph::g_maxEventsPerBlock);
			graph::EventBuffer fader(graph::g_maxEventsPerBlock);
			graph::EventBuffer events(graph::g_maxEventsPerBlock);
			player.play(transport, processors, slots, source, fader, events);
			for (uint32_t i = 0; i < block; ++i)
			{
				const auto input = static_cast<float>(0.25 + (0.25 * std::sin(0.01 * (rendered + i))));
				audio[0][i] = input;
				audio[1][i] = -input;
			}
			graph::EventBuffer eventsOut(graph::g_maxEventsPerBlock);
			slot->process({buffers.data(), 2, block, events, eventsOut, transport});
			output.insert(output.end(), audio[0].begin(), audio[0].begin() + block);
		}
		slot->deactivate();
		return output;
	};

	constexpr uint32_t frames = 2048;
	const std::vector<float> vst3Output = render(std::move(vst3Plugin), vst3Info, true, frames);
	const std::vector<float> clapOutput = render(std::move(clapPlugin), clapInfo, false, frames);
	REQUIRE(vst3Output.size() == frames);
	REQUIRE(clapOutput.size() == frames);

	// The VST3 render follows the exact linear gain at every sample, and the CLAP render nulls with it within the
	// sampled grid's tolerance.
	double worst = 0.0;
	for (uint32_t i = 0; i < frames; ++i)
	{
		const double decibels =
			startDecibels + ((endDecibels - startDecibels) * static_cast<double>(i) / static_cast<double>(rampFrames));
		const double gain = std::pow(10.0, decibels / 20.0);
		const auto input = static_cast<float>(0.25 + (0.25 * std::sin(0.01 * i)));
		const double expected = input * gain;
		CHECK(std::abs(vst3Output[i] - expected) < 1e-5);
		worst = std::max(worst, std::abs(static_cast<double>(vst3Output[i]) - clapOutput[i]));
	}
	INFO("worst difference " << worst);
	CHECK(worst < 5e-4);
}
