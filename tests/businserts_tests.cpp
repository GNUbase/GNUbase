// SPDX-License-Identifier: GPL-3.0-or-later
// Insert effects on output busses, the master effects (#2911, reference manual pp. 544-545), and copies of inserts
// (plugin.copy, #2914, p. 546).
#include "engine/document/document.h"
#include "engine/document/serialize.h"
#include "engine/engine.h"
#include "testutils/heldjob.h"
#include "testutils/testutils.h"

#ifndef GNUBASE_NO_TEST_PLUGINS
#include "pluginhost/testformat.h"
#endif

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_floating_point.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>
#include <pugixml.hpp>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <iterator>
#include <map>
#include <memory>
#include <string>
#include <utility>
#include <variant>
#include <vector>

using namespace gnubase::engine;
using Catch::Matchers::ContainsSubstring;
using Catch::Matchers::WithinAbs;
using gnubase::test::waitForPlugin;

namespace
{
	constexpr int64_t g_block = 4800;
	constexpr uint32_t g_gain = 0;           // gainPan's gain in dB
	constexpr uint32_t g_limiterCeiling = 1; // the limiter's ceiling in dB
	constexpr int64_t g_limiterLatency = 48; // its look-ahead at 48 kHz

	Json run(Client& client, const std::string& command, Json parameters = Json::object())
	{
		const Result result = client.call(command, std::move(parameters));
		INFO(command << " failed: " << result.error);
		REQUIRE(result.ok());
		return result.value;
	}

	std::string reject(Client& client, const std::string& command, Json parameters)
	{
		const Result result = client.call(command, std::move(parameters));
		INFO(command << " succeeded: " << result.value.dump());
		REQUIRE(!result.ok());
		return result.error;
	}

	Json busOf(Client& client, ObjectId id)
	{
		const Json project = run(client, "project.get");
		for (const Json& bus : project.at("busses"))
			if (bus.at("id") == id)
				return bus;
		return nullptr;
	}

	ObjectId bus(Client& client, const char* direction)
	{
		const Json project = run(client, "project.get");
		for (const Json& bus : project.at("busses"))
			if (bus.at("direction") == direction)
				return bus.at("id").get<ObjectId>();
		return 0;
	}

	ObjectId addTrack(Client& client, const Json& parameters)
	{
		return run(client, "track.add", parameters).at("channel").at("id").get<ObjectId>();
	}

	ObjectId insert(Client& client, ObjectId owner, const char* plugin)
	{
		return run(client, "plugin.insert", {{"channel", owner}, {"plugin", plugin}})
			.at("slot")
			.at("id")
			.get<ObjectId>();
	}

	std::vector<ObjectId> slotIds(Client& client, ObjectId owner)
	{
		std::vector<ObjectId> ids;
		const Json slots = run(client, "plugin.list", {{"channel", owner}}).at("slots");
		for (const Json& slot : slots)
			ids.push_back(slot.at("id").get<ObjectId>());
		return ids;
	}

	Json target(ObjectId slot, uint32_t parameter)
	{
		return {{"type", "plugin"}, {"slot", slot}, {"parameter", parameter}};
	}

	void setParameter(Client& client, ObjectId owner, ObjectId slot, uint32_t parameter, double value)
	{
		run(client, "parameter.set", {{"channel", owner}, {"target", target(slot, parameter)}, {"value", value}});
	}

	double parameterValue(Client& client, ObjectId owner, ObjectId slot, uint32_t parameter)
	{
		return run(client, "parameter.get", {{"channel", owner}, {"target", target(slot, parameter)}})
			.at("parameter")
			.at("value")
			.get<double>();
	}

	// The names of the events since the last call that are about busses, channels and slots.
	std::vector<std::string> events(Client& client)
	{
		std::vector<std::string> names;
		while (const auto message = client.poll())
			if (const auto* event = std::get_if<Event>(&*message))
				if (event->name.rfind("bus.", 0) == 0 || event->name.rfind("channel.", 0) == 0 ||
					event->name.rfind("plugin.", 0) == 0)
					names.push_back(event->name);
		return names;
	}

	// Monitored audio tracks of a sine of the peak level in dBFS each on the device input, rendered offline.
	void monitorSine(Client& client, int tracks, double dbfs)
	{
		for (int i = 0; i < tracks; ++i)
			run(client, "channel.set", {{"channel", addTrack(client, {{"type", "audio"}})}, {"monitor", true}});
		run(client, "audio.setDevice",
			{{"sampleRate", 48000.0}, {"blockSize", 64}, {"captureSeconds", 60},
				{"input",
					{{"processor", "sine"},
						{"parameters", {{"Frequency", 1000.0}, {"Level", std::pow(10.0, dbfs / 20.0)}}}}}});
	}

	std::vector<float> capture(Client& client, int64_t start, int64_t frames)
	{
		return run(client, "audio.capture", {{"channel", 0}, {"start", start}, {"frames", frames}})
			.at("samples")
			.get<std::vector<float>>();
	}

	// Renders until changes settled and measures the left output's peak level in dBFS.
	double peakDb(Client& client)
	{
		run(client, "audio.render", {{"frames", 3 * g_block}});
		const auto captured = run(client, "audio.analyze", {{"channels", {0}}}).at("frames").get<int64_t>();
		float peak = 0.0f;
		for (const float sample : capture(client, captured - g_block, g_block))
			peak = std::max(peak, std::abs(sample));
		return peak > 0.0f ? 20.0 * std::log10(static_cast<double>(peak)) : -200.0;
	}

	// The index of the graph's node of a kind and object.
	size_t nodeAt(const Json& nodes, const char* kind, ObjectId object)
	{
		const auto found = std::find_if(nodes.begin(), nodes.end(),
			[&](const Json& node) { return node.at("kind") == kind && node.at("object") == object; });
		REQUIRE(found != nodes.end());
		return static_cast<size_t>(std::distance(nodes.begin(), found));
	}

	// Puts an event of a rising ramp at the start of a track, which gets the linear time base.
	void addRamp(Client& client, const gnubase::test::TempDir& dir, int64_t frames)
	{
		const Json added = run(client, "track.add", {{"type", "audio"}});
		const Json track = added.at("track").at("id");
		run(client, "track.set", {{"track", track}, {"timeBase", "linear"}});
		gnubase::test::Audio audio;
		audio.channels = 2;
		for (int64_t frame = 0; frame < frames; ++frame)
			for (int channel = 0; channel < 2; ++channel)
				audio.samples.push_back(0.25f + (0.25f * static_cast<float>(frame) / static_cast<float>(frames)));
		const std::filesystem::path file = dir.path() / "ramp.wav";
		gnubase::test::writeWav(file, audio);
		const Json media = run(client, "media.add", {{"path", file.u8string()}}).at("media").at("id");
		const Json clip = run(client, "clip.add", {{"media", media}}).at("clip").at("id");
		run(client, "audioEvent.add",
			{{"track", track}, {"clip", clip}, {"position", 0}, {"offset", 0}, {"length", frames}});
	}
}

TEST_CASE("an insert on the main output bus processes the whole mix, before or after its fader", "[integration]")
{
	Engine engine;
	Client client(engine);
	monitorSine(client, 2, -12.0); // the mix is at -6 dBFS
	const ObjectId main = bus(client, "output");
	CHECK_THAT(peakDb(client), WithinAbs(-6.0, 0.1));
	const ObjectId gain = insert(client, main, "builtin:gainPan");
	const ObjectId limiter = insert(client, main, "builtin:limiter");
	waitForPlugin(client, gain);
	waitForPlugin(client, limiter);
	setParameter(client, main, gain, g_gain, -12.0);
	setParameter(client, main, limiter, g_limiterCeiling, -20.0);
	run(client, "bus.set", {{"bus", main}, {"volume", -6.0}});
	// Both before the fader: gain to -18 dB, limited to -20 dB, then the fader to -26 dB.
	CHECK_THAT(peakDb(client), WithinAbs(-26.0, 0.5));
	// The limiter after the fader: gain to -18 dB, the fader to -24 dB, below the ceiling.
	run(client, "bus.set", {{"bus", main}, {"preFaderSlots", 1}});
	CHECK_THAT(peakDb(client), WithinAbs(-24.0, 0.5));

	// The bus's meter shows its output, after the post-fader slots.
	setParameter(client, main, limiter, g_limiterCeiling, -30.0);
	CHECK_THAT(peakDb(client), WithinAbs(-30.0, 0.5));
	const Json meter = run(client, "meter.get", {{"channels", Json::array({main})}}).at("channels").at(0);
	CHECK_THAT(meter.at("peak").at(0).get<double>(), WithinAbs(-30.0, 0.5));

	// The bus's own node, which the device plays, comes last.
	const Json nodes = run(client, "graph.get").at("nodes");
	const size_t source = nodeAt(nodes, "busSource", main);
	const size_t gainNode = nodeAt(nodes, "pluginSlot", gain);
	const size_t fader = nodeAt(nodes, "busFader", main);
	const size_t limiterNode = nodeAt(nodes, "pluginSlot", limiter);
	CHECK(nodes.at(source).at("audioInputs").size() >= 2); // the tracks
	CHECK(nodes.at(gainNode).at("audioInputs") == Json::array({source}));
	CHECK(nodes.at(fader).at("audioInputs") == Json::array({gainNode}));
	CHECK(nodes.at(limiterNode).at("audioInputs") == Json::array({fader}));
	CHECK(nodes.at(nodeAt(nodes, "outputBus", main)).at("audioInputs") == Json::array({limiterNode}));

	// Bypassed and inactive ones pass the mix.
	run(client, "plugin.set", {{"slot", gain}, {"bypass", true}});
	run(client, "plugin.set", {{"slot", limiter}, {"active", false}});
	CHECK_THAT(peakDb(client), WithinAbs(-12.0, 0.1));
}

TEST_CASE("the strip's pre section runs before a bus's inserts and its dynamics after them", "[integration]")
{
	Engine engine;
	Client client(engine);
	monitorSine(client, 1, -12.0);
	const ObjectId main = bus(client, "output");
	const ObjectId limiter = insert(client, main, "builtin:limiter");
	waitForPlugin(client, limiter);
	setParameter(client, main, limiter, g_limiterCeiling, -20.0);
	// The pre gain drives the insert, which holds the level.
	run(client, "bus.set", {{"bus", main}, {"pre", {{"gain", 6.0}}}});
	CHECK_THAT(peakDb(client), WithinAbs(-20.0, 0.5));
	// The strip's limiter limits what the insert put out.
	run(client, "bus.set", {{"bus", main}, {"strip", {{"limiter", {{"on", true}, {"threshold", -30.0}}}}}});
	CHECK_THAT(peakDb(client), WithinAbs(-30.0, 0.5));
}

TEST_CASE("latency on an output bus delays tracks, metronome and other outputs alike, on any number of threads",
	"[integration]")
{
	static constexpr int64_t frames = 30000; // more than a beat at 120 bpm
	const auto render = [](bool limited, int preFaderSlots, int threads)
	{
		Engine engine;
		Client client(engine);
		const gnubase::test::TempDir dir;
		run(client, "audio.setDevice",
			{{"sampleRate", 48000.0}, {"blockSize", 64}, {"captureSeconds", 2}, {"inputChannels", 0},
				{"outputChannels", 4}});
		run(client, "metronome.set", {{"whilePlaying", true}, {"audio", {{"level", -12.0}}}});
		run(client, "transport.set", {{"metronome", true}});
		addRamp(client, dir, frames);
		const ObjectId main = bus(client, "output");
		const ObjectId spare =
			run(client, "bus.add", {{"direction", "output"}, {"ports", Json::array({"Output 3", "Output 4"})}})
				.at("bus")
				.at("id")
				.get<ObjectId>();
		const Json project = run(client, "project.get");
		run(client, "channel.set",
			{{"channel", project.at("channels").at(0).at("id")},
				{"directRouting",
					{{"summing", true},
						{"routes", Json::array({{{"slot", 2}, {"destination", spare}, {"active", true}}})}}}});
		run(client, "bus.set", {{"bus", main}, {"preFaderSlots", preFaderSlots}});
		if (limited) // the mix stays below its ceiling
			waitForPlugin(client, insert(client, main, "builtin:limiter"));
		run(client, "audio.setProcessing", {{"threads", threads}});
		run(client, "transport.play");
		run(client, "audio.render", {{"frames", frames}});
		return std::vector<std::vector<float>>{capture(client, 0, frames),
			run(client, "audio.capture", {{"channel", 2}, {"start", 0}, {"frames", frames}})
				.at("samples")
				.get<std::vector<float>>()};
	};
	const std::vector<std::vector<float>> plain = render(false, 16, 1);
	REQUIRE(plain.size() == 2);
	for (const int preFaderSlots : {16, 0})
	{
		CAPTURE(preFaderSlots);
		const std::vector<std::vector<float>> late = render(true, preFaderSlots, 1);
		REQUIRE(late.size() == 2);
		for (size_t output = 0; output < 2; ++output)
		{
			CAPTURE(output);
			const std::vector<float> expected(plain[output].begin(), plain[output].end() - g_limiterLatency);
			CHECK(std::vector<float>(late[output].begin() + g_limiterLatency, late[output].end()) == expected);
		}
		CHECK(render(true, preFaderSlots, 8) == late);
	}
	// The main mix has the click, the spare bus only the track.
	CHECK(plain[0] != plain[1]);
}

TEST_CASE("an exported mixdown has the output bus's inserts, as playback has them", "[integration]")
{
	constexpr int64_t frames = 9600;
	Engine engine;
	Client client(engine);
	const gnubase::test::TempDir dir;
	run(client, "audio.setDevice",
		{{"sampleRate", 48000.0}, {"blockSize", 64}, {"captureSeconds", 2}, {"inputChannels", 0}});
	addRamp(client, dir, frames);
	const ObjectId main = bus(client, "output");
	const ObjectId gain = insert(client, main, "builtin:gainPan");
	const ObjectId limiter = insert(client, main, "builtin:limiter");
	waitForPlugin(client, gain);
	waitForPlugin(client, limiter);
	setParameter(client, main, gain, g_gain, 3.0);
	setParameter(client, main, limiter, g_limiterCeiling, -9.0);
	run(client, "bus.set", {{"bus", main}, {"volume", -3.0}, {"preFaderSlots", 1}});
	// Other settings glide where playback starts, so both start with these.
	run(client, "audio.render", {{"frames", 4800}});
	run(client, "transport.play");
	const auto start = run(client, "audio.analyze", {{"channels", {0}}}).at("frames").get<int64_t>();
	run(client, "audio.render", {{"frames", frames + g_limiterLatency}});
	const std::vector<float> played = capture(client, start + g_limiterLatency, frames);
	run(client, "transport.stop");

	const Json job = gnubase::test::waitForJob(client,
		run(client, "mixdown.export",
			{{"folder", dir.path().u8string()}, {"name", "mix"}, {"start", 0}, {"end", frames},
				{"sampleFormat", "float32"}})
			.at("job")
			.at("id")
			.get<uint64_t>());
	INFO(job.dump());
	REQUIRE(job.at("state") == "done");
	const gnubase::test::Audio exported = gnubase::test::readWav(
		std::filesystem::u8path(job.at("result").at("files").at(0).at("path").get<std::string>()));
	REQUIRE(exported.channels == 2);
	REQUIRE(exported.samples.size() == played.size() * 2);
	float difference = 0.0f;
	float peak = 0.0f;
	for (size_t frame = 0; frame < played.size(); ++frame)
	{
		difference = std::max(difference, std::abs(exported.samples[2 * frame] - played[frame]));
		peak = std::max(peak, std::abs(played[frame]));
	}
	CHECK(difference < 1e-6f);
	CHECK_THAT(20.0 * std::log10(static_cast<double>(peak)), WithinAbs(-9.0, 0.2));
}

TEST_CASE("the plugin commands work on an output bus's slots, with undo and events", "[unit]")
{
	Engine engine;
	Client client(engine);
	const ObjectId main = bus(client, "output");
	const ObjectId channel = addTrack(client, {{"type", "audio"}});
	events(client);

	const ObjectId eq = insert(client, main, "builtin:eq");
	CHECK(events(client) == std::vector<std::string>{"bus.changed", "plugin.added"});
	CHECK(busOf(client, main).at("slots") == Json::array({eq}));
	CHECK(run(client, "plugin.get", {{"slot", eq}}).at("slot").at("channel") == main);
	CHECK(run(client, "plugin.get", {{"slot", eq}}).at("slot").at("preFader") == true);
	run(client, "history.undo");
	CHECK(events(client) == std::vector<std::string>{"bus.changed", "plugin.removed"});
	CHECK(slotIds(client, main).empty());
	run(client, "history.redo");
	CHECK(events(client) == std::vector<std::string>{"bus.changed", "plugin.added"});

	// Its plugins' parameters are the only ones parameter.* has of a bus.
	const Json parameters = run(client, "parameter.list", {{"channel", main}}).at("parameters");
	REQUIRE(!parameters.empty());
	CHECK(std::all_of(
		parameters.begin(), parameters.end(), [eq](const Json& each) { return each.at("target").at("slot") == eq; }));
	setParameter(client, main, eq, 0, 1.0);
	CHECK(parameterValue(client, main, eq, 0) == 1.0);
	run(client, "history.undo");
	CHECK(parameterValue(client, main, eq, 0) == 0.0);
	CHECK_THAT(reject(client, "parameter.set", {{"channel", main}, {"target", {{"type", "volume"}}}, {"value", 0.0}}),
		ContainsSubstring("bus.set"));
	run(client, "parameter.set", {{"channel", main}, {"target", target(eq, 0)}, {"released", true}});

	// Between a channel and the bus, both ways; a move announces the bus first, as undo does. The lanes stay behind.
	const ObjectId gain = insert(client, channel, "builtin:gainPan");
	setParameter(client, channel, gain, g_gain, -3.0);
	const Json project = run(client, "project.get");
	run(client, "automationLane.add", {{"track", project.at("tracks").at(0).at("id")}, {"target", target(gain, 0)}});
	events(client);
	run(client, "plugin.move", {{"slot", gain}, {"channel", main}, {"index", 0}});
	const std::vector<std::string> moved{"bus.changed", "channel.changed", "plugin.changed"};
	CHECK(events(client) == moved);
	CHECK(slotIds(client, main) == std::vector<ObjectId>{gain, eq});
	CHECK(slotIds(client, channel).empty());
	CHECK(run(client, "project.get").at("automation").empty());
	CHECK(parameterValue(client, main, gain, g_gain) == -3.0);
	run(client, "history.undo");
	CHECK(events(client) == moved);
	CHECK(slotIds(client, channel) == std::vector<ObjectId>{gain});
	CHECK(run(client, "project.get").at("automation").size() == 1);
	run(client, "history.redo");
	run(client, "plugin.move", {{"slot", gain}, {"index", 1}});
	CHECK(slotIds(client, main) == std::vector<ObjectId>{eq, gain});
	run(client, "plugin.move", {{"slot", eq}, {"channel", channel}, {"index", 0}});
	CHECK(slotIds(client, main) == std::vector<ObjectId>{gain});
	run(client, "plugin.remove", {{"slot", eq}});

	// The divider is the bus's.
	run(client, "bus.set", {{"bus", main}, {"preFaderSlots", 0}});
	CHECK(run(client, "plugin.get", {{"slot", gain}}).at("slot").at("preFader") == false);
	run(client, "history.undo");
	CHECK(busOf(client, main).at("preFaderSlots") == 16);

	// An input bus has inserts too; child busses have none.
	const ObjectId child = run(client, "bus.add", {{"parent", main}, {"format", "mono"}, {"parentChannels", {0}}})
							   .at("bus")
							   .at("id")
							   .get<ObjectId>();
	const ObjectId input = bus(client, "input");
	const ObjectId inputEq = insert(client, input, "builtin:eq");
	CHECK(busOf(client, input).at("slots") == Json::array({inputEq}));
	CHECK(run(client, "plugin.get", {{"slot", inputEq}}).at("slot").at("channel") == input);
	run(client, "bus.set", {{"bus", input}, {"preFaderSlots", 0}});
	CHECK(run(client, "plugin.get", {{"slot", inputEq}}).at("slot").at("preFader") == false);
	run(client, "history.undo");
	CHECK(busOf(client, input).at("preFaderSlots") == 16);
	CHECK(!run(client, "parameter.list", {{"channel", input}}).at("parameters").empty());
	CHECK_THAT(reject(client, "plugin.insert", {{"channel", child}, {"plugin", "builtin:eq"}}),
		ContainsSubstring("top-level busses"));
	reject(client, "plugin.move", {{"slot", gain}, {"channel", child}, {"index", 0}});
	reject(client, "bus.set", {{"bus", child}, {"preFaderSlots", 1}});
	reject(client, "parameter.list", {{"channel", child}});
	CHECK(!busOf(client, child).contains("slots"));
	const ObjectId mono = addTrack(client, {{"type", "audio"}, {"format", "mono"}});
	CHECK_THAT(reject(client, "plugin.set", {{"slot", gain}, {"split", {{"left", mono}, {"right", mono}}}}),
		ContainsSubstring("on a bus"));
	// Nor is an output bus's plugin a routing destination.
	reject(client, "channel.set", {{"channel", channel}, {"output", gain}});

	// Sixteen at most.
	while (slotIds(client, main).size() < 16)
		insert(client, main, "builtin:eq");
	CHECK_THAT(reject(client, "plugin.insert", {{"channel", main}, {"plugin", "builtin:eq"}}),
		ContainsSubstring("at most 16"));
}

TEST_CASE("a bus insert's parameter writes with the bus's Write Automation, and not with a track's", "[integration]")
{
	Engine engine;
	Client client(engine);
	run(client, "audio.setDevice", {{"sampleRate", 48000.0}, {"blockSize", 64}, {"captureSeconds", 1}});
	const ObjectId main = bus(client, "output");
	const Json track = run(client, "track.add", {{"type", "audio"}});
	run(client, "track.set", {{"track", track.at("track").at("id")}, {"writeAutomation", true}});
	const ObjectId gain = insert(client, main, "builtin:gainPan");
	waitForPlugin(client, gain);
	run(client, "transport.play");
	run(client, "audio.render", {{"frames", 4800}});
	setParameter(client, main, gain, g_gain, -6.0);
	run(client, "parameter.set", {{"channel", main}, {"target", target(gain, g_gain)}, {"released", true}});
	CHECK_THAT(parameterValue(client, main, gain, g_gain), WithinAbs(-6.0, 1e-9));
	CHECK(run(client, "project.get").at("automation").empty());

	// The bus's W writes every parameter of the bus, creating the lane.
	run(client, "bus.set", {{"bus", main}, {"writeAutomation", true}});
	setParameter(client, main, gain, g_gain, -9.0);
	Json automation = run(client, "project.get").at("automation");
	REQUIRE(automation.size() == 1);
	CHECK(automation.at(0).at("bus") == main);
	CHECK(automation.at(0).at("target") == target(gain, g_gain));
	CHECK(!automation.at(0).at("points").empty());

	// A track's own control does write then too.
	run(client, "parameter.set",
		{{"channel", track.at("channel").at("id")}, {"target", {{"type", "volume"}}}, {"value", -6.0}});
	automation = run(client, "project.get").at("automation");
	CHECK(automation.size() == 2);
}

TEST_CASE("a removed or replaced output bus takes its plugins with it, and undo brings them back", "[unit]")
{
	const gnubase::test::TempDir dir;
	Engine engine(gnubase::audio::makeBackends(), dir.path() / "settings");
	Client client(engine);
	run(client, "bus.savePreset", {{"direction", "output"}, {"name", "Plain"}});
	const ObjectId main = bus(client, "output");
	const ObjectId gain = insert(client, main, "builtin:gainPan");
	setParameter(client, main, gain, g_gain, -3.0);
	run(client, "bus.set", {{"bus", main}, {"preFaderSlots", 0}});
	const Json before = run(client, "project.get");
	const auto goesAndComesBack = [&]
	{
		CHECK(run(client, "project.get").at("slots").empty());
		reject(client, "plugin.get", {{"slot", gain}});
		run(client, "history.undo");
		CHECK(run(client, "project.get") == before);
	};
	events(client);
	run(client, "bus.remove", {{"bus", main}});
	CHECK(events(client) == std::vector<std::string>{"bus.removed"});
	run(client, "history.undo");
	CHECK(events(client) == std::vector<std::string>{"bus.added"}); // which has its slots
	run(client, "history.redo");
	goesAndComesBack();
	run(client, "bus.applyPreset", {{"direction", "output"}, {"name", "Plain"}});
	goesAndComesBack();
	run(client, "mixer.resetChannels", {{"channels", Json::array({main})}});
	CHECK(busOf(client, main).at("preFaderSlots") == 16);
	goesAndComesBack();
}

TEST_CASE("FX chain presets and mixer snapshots keep an output bus's inserts", "[unit]")
{
	const gnubase::test::TempDir dir;
	Engine engine(gnubase::audio::makeBackends(), dir.path() / "settings");
	Client client(engine);
	run(client, "audio.setDevice", {{"sampleRate", 48000.0}, {"blockSize", 64}});
	const ObjectId main = bus(client, "output");
	const ObjectId gain = insert(client, main, "builtin:gainPan");
	waitForPlugin(client, gain);
	setParameter(client, main, gain, g_gain, -3.0);
	run(client, "bus.set", {{"bus", main}, {"preFaderSlots", 0}});
	run(client, "audio.render", {{"frames", 64}});

	run(client, "mixer.saveSnapshot");
	const Json saved = run(client, "channel.saveFxChainPreset", {{"channel", main}, {"name", "Master"}});
	REQUIRE(gnubase::test::waitForJob(client, saved.at("job").at("id").get<uint64_t>()).at("state") == "done");
	const auto restored = [&]
	{
		const std::vector<ObjectId> slots = slotIds(client, main);
		REQUIRE(slots.size() == 1);
		CHECK(parameterValue(client, main, slots.front(), g_gain) == -3.0);
		CHECK(busOf(client, main).at("preFaderSlots") == 0);
	};
	const auto change = [&]
	{
		run(client, "mixer.resetChannels", {{"channels", Json::array({main})}});
		insert(client, main, "builtin:eq");
	};
	change();
	const Json loaded = run(client, "channel.loadFxChainPreset", {{"channel", main}, {"name", "Master"}});
	CHECK(loaded.at("bus") == busOf(client, main));
	restored();
	change();
	run(client, "mixer.recallSnapshot", {{"snapshot", 1}});
	restored();
	// A recall of what is there keeps the plugins.
	const std::vector<ObjectId> kept = slotIds(client, main);
	run(client, "mixer.recallSnapshot", {{"snapshot", 1}});
	CHECK(slotIds(client, main) == kept);
}

TEST_CASE("an output bus's inserts are saved in the project file, and in project.xml as master channel devices",
	"[integration]")
{
	const gnubase::test::TempDir dir;
	Engine engine;
	Client client(engine);
	const ObjectId main = bus(client, "output");
	const ObjectId gain = insert(client, main, "builtin:gainPan");
	const ObjectId limiter = insert(client, main, "builtin:limiter");
	setParameter(client, main, gain, g_gain, -3.0);
	run(client, "plugin.set", {{"slot", limiter}, {"bypass", true}});
	run(client, "bus.set", {{"bus", main}, {"preFaderSlots", 1}});
	const Json before = run(client, "project.get");
	const std::string file = (dir.path() / "master.dawproject").u8string();
	run(client, "project.save", {{"path", file}});
	run(client, "project.new");
	run(client, "project.load", {{"path", file}});
	const Json after = run(client, "project.get");
	CHECK(after.at("busses") == before.at("busses"));
	CHECK(after.at("slots") == before.at("slots"));

	// Without GNUbase's entry, project.xml has them.
	std::map<std::string, std::string> entries = gnubase::test::readZip(file);
	pugi::xml_document xml;
	REQUIRE(xml.load_string(entries.at("project.xml").c_str()));
	const pugi::xml_node devices =
		xml.child("Project").child("Structure").child("Track").child("Channel").child("Devices");
	CHECK(std::string(devices.parent().attribute("role").as_string()) == "master");
	CHECK(std::distance(devices.begin(), devices.end()) == 2);
	REQUIRE(entries.erase("gnubase.json") == 1);
	const std::string foreign = (dir.path() / "foreign.dawproject").u8string();
	gnubase::test::writeZip(foreign, entries);
	run(client, "project.load", {{"path", foreign}});
	const ObjectId read = bus(client, "output");
	const Json slots = run(client, "plugin.list", {{"channel", read}}).at("slots");
	REQUIRE(slots.size() == 2);
	CHECK(slots.at(0).at("plugin") == "builtin:gainPan");
	CHECK(slots.at(1).at("plugin") == "builtin:limiter");
	CHECK(slots.at(1).at("bypass") == true);
	CHECK(parameterValue(client, read, slots.at(0).at("id").get<ObjectId>(), g_gain) == -3.0);

	// A bus that lists another's slot, or a slot that nothing lists, is a damaged file.
	Json damaged = before;
	for (Json& each : damaged.at("busses"))
		if (each.at("id") == main)
			each["slots"] = Json::array({gain});
	CHECK_THROWS(projectFromJson(damaged));
	CHECK_NOTHROW(projectFromJson(before));
}

TEST_CASE("a master effect isn't in a complete signal path rendered without Master FX", "[integration]")
{
	const gnubase::test::TempDir dir;
	Engine engine;
	Client client(engine);
	run(client, "audio.setDevice", {{"sampleRate", 48000.0}, {"blockSize", 64}, {"inputChannels", 0}});
	run(client, "project.save", {{"path", (dir.path() / "render.dawproject").u8string()}});
	addRamp(client, dir, 4800);
	const ObjectId main = bus(client, "output");
	const ObjectId gain = insert(client, main, "builtin:gainPan");
	waitForPlugin(client, gain);
	setParameter(client, main, gain, g_gain, -20.0);
	const Json track = run(client, "project.get").at("tracks").at(0).at("id");
	const auto peak = [&](const char* processing)
	{
		const Json job = gnubase::test::waitForJob(client,
			run(client, "track.renderInPlace", {{"tracks", Json::array({track})}, {"processing", processing}})
				.at("job")
				.at("id")
				.get<uint64_t>());
		INFO(job.dump());
		REQUIRE(job.at("state") == "done");
		std::string path;
		const Json project = run(client, "project.get");
		for (const Json& media : project.at("media"))
			if (media.at("id") == job.at("result").at("media").at(0))
				path = media.at("path").get<std::string>();
		float highest = 0.0f;
		for (const float sample : gnubase::test::readWav(std::filesystem::u8path(path)).samples)
			highest = std::max(highest, std::abs(sample));
		run(client, "history.undo");
		return static_cast<double>(highest);
	};
	CHECK_THAT(peak("completeSignalPath"), WithinAbs(0.5, 0.01));
	CHECK_THAT(peak("completeSignalPathMasterFx"), WithinAbs(0.05, 0.001));
}

#ifndef GNUBASE_NO_TEST_PLUGINS
TEST_CASE("a plugin on an output bus takes side-chain sources", "[integration]")
{
	Engine engine;
	engine.setRenderPluginFactory([](const std::string& plugin, uint32_t /*channels*/, gnubase::plugin::Host& host)
		{ return gnubase::testformat::createTestPlugin(plugin, host); });
	Client client(engine);
	const ObjectId main = bus(client, "output");
	// Nothing hears this one, so an export leaves it out, and the source is at another place in what is rendered.
	run(client, "channel.set", {{"channel", addTrack(client, {{"type", "audio"}})}, {"output", 0}});
	const Json sourceTrack = run(client, "track.add", {{"type", "audio"}});
	const ObjectId source = sourceTrack.at("channel").at("id").get<ObjectId>();
	addTrack(client, {{"type", "audio"}}); // a silent one in the main mix
	run(client, "channel.set", {{"channel", source}, {"monitor", true}, {"output", 0}});
	const ObjectId gain = insert(client, main, "builtin:gainPan");
	const Json sources = Json::array({{{"input", 0}, {"channel", source}, {"level", -6.0}, {"preFader", false}}});
	run(client, "plugin.set", {{"slot", gain}, {"sideChain", sources}});
	// The test side-chain plugin adds its side-chain input to its main one.
	const gnubase::test::TempDir dir;
	const std::string file = (dir.path() / "sidechain.dawproject").u8string();
	run(client, "project.save", {{"path", file}});
	std::map<std::string, std::string> entries = gnubase::test::readZip(file);
	Json extension = Json::parse(entries.at("gnubase.json"));
	extension.at("project").at("slots").at(0)["plugin"] = "test:sidechain";
	entries["gnubase.json"] = extension.dump();
	gnubase::test::writeZip(file, entries);
	run(client, "project.load", {{"path", file}});
	run(client, "audio.setDevice",
		{{"sampleRate", 48000.0}, {"blockSize", 64}, {"captureSeconds", 60},
			{"input", {{"processor", "sine"}, {"parameters", {{"Level", 0.5}}}}}});
	waitForPlugin(client, gain);
	CHECK_THAT(peakDb(client), WithinAbs(-12.0, 0.1));

	// An export has the source's events in the plugin's side-chain too.
	constexpr int64_t frames = 9600;
	const std::filesystem::path wav = dir.path() / "source.wav";
	gnubase::test::writeWav(wav, {std::vector<float>(static_cast<size_t>(frames), 0.25f), 1, 48000});
	const Json media = run(client, "media.add", {{"path", wav.u8string()}}).at("media").at("id");
	const Json clip = run(client, "clip.add", {{"media", media}}).at("clip").at("id");
	run(client, "audioEvent.add",
		{{"track", sourceTrack.at("track").at("id")}, {"clip", clip}, {"position", 0}, {"offset", 0},
			{"length", frames}});
	const auto exported = [&](const Json& more)
	{
		Json parameters = {{"folder", dir.path().u8string()}, {"name", "mix"}, {"start", 0}, {"end", frames},
			{"sampleFormat", "float32"}};
		parameters.update(more);
		const Json job = gnubase::test::waitForJob(
			client, run(client, "mixdown.export", parameters).at("job").at("id").get<uint64_t>());
		INFO(job.dump());
		REQUIRE(job.at("state") == "done");
		const gnubase::test::Audio audio = gnubase::test::readWav(
			std::filesystem::u8path(job.at("result").at("files").at(0).at("path").get<std::string>()));
		REQUIRE(audio.samples.size() == static_cast<size_t>(2 * frames));
		return audio.samples;
	};
	const double keyed = 0.25 * std::pow(10.0, -6.0 / 20.0);
	CHECK_THAT(exported(Json::object())[frames], WithinAbs(keyed, 0.001));

	// So has the complete signal path of the source, with the master effects only.
	run(client, "channel.set", {{"channel", source}, {"output", main}});
	const std::vector<float> mix = exported(Json::object());
	const Json path = {{"channels", Json::array({source})}, {"processing", "completeSignalPathMasterFx"}};
	CHECK(exported(path) == mix);
	const std::vector<float> plain =
		exported({{"channels", Json::array({source})}, {"processing", "completeSignalPath"}});
	CHECK_THAT(mix[frames] - plain[frames], WithinAbs(keyed, 0.001));
	run(client, "channel.set", {{"channel", source}, {"output", 0}});

	// A track that records the bus would get its own audio back.
	const ObjectId recording = addTrack(client, {{"type", "audio"}});
	run(client, "channel.set", {{"channel", recording}, {"input", main}, {"output", 0}});
	CHECK_THAT(reject(client, "plugin.set",
				   {{"slot", gain}, {"sideChain", Json::array({{{"input", 0}, {"channel", recording}}})}}),
		ContainsSubstring("loop"));
	// The source goes with its track.
	run(client, "track.remove", {{"track", sourceTrack.at("track").at("id")}});
	CHECK(!run(client, "plugin.get", {{"slot", gain}}).at("slot").contains("sideChain"));
}
#endif

TEST_CASE("a side-chain can't close a loop through an input bus's child", "[integration]")
{
	Engine engine;
	Client client(engine);
	run(client, "audio.setDevice", {{"sampleRate", 48000.0}, {"blockSize", 64}, {"captureSeconds", 1}});
	const ObjectId input = bus(client, "input");
	const ObjectId gain = insert(client, input, "builtin:gainPan");
	waitForPlugin(client, gain);
	const ObjectId child = run(client, "bus.add", {{"parent", input}, {"format", "mono"}, {"parentChannels", {0}}})
							   .at("bus")
							   .at("id")
							   .get<ObjectId>();
	// An insert on the parent and a track that records the child bus: parent -> child -> track -> insert -> parent
	// would be a loop, so the side-chain cannot take the track.
	const ObjectId recording = addTrack(client, {{"type", "audio"}});
	run(client, "channel.set", {{"channel", recording}, {"input", child}});
	Json before = run(client, "project.get");
	CHECK_THAT(reject(client, "plugin.set",
				   {{"slot", gain}, {"sideChain", Json::array({{{"input", 0}, {"channel", recording}}})}}),
		ContainsSubstring("loop"));
	CHECK(run(client, "project.get") == before);
	// And in the other order: a side-chain from a track that records nothing yet, then an input that would close
	// the loop through the child bus.
	const ObjectId other = addTrack(client, {{"type", "audio"}});
	run(client, "channel.set", {{"channel", other}, {"input", 0}});
	run(client, "plugin.set", {{"slot", gain}, {"sideChain", Json::array({{{"input", 0}, {"channel", other}}})}});
	before = run(client, "project.get");
	CHECK_THAT(reject(client, "channel.set", {{"channel", other}, {"input", child}}), ContainsSubstring("loop"));
	CHECK(run(client, "project.get") == before);
	// The project's graph still builds and processes.
	run(client, "audio.render", {{"frames", 64}});
	CHECK(!run(client, "graph.get").at("nodes").empty());
}

TEST_CASE("plugin.copy puts an independent copy with the plugin's settings into a slot", "[unit]")
{
	Engine engine;
	Client client(engine);
	const ObjectId main = bus(client, "output");
	const ObjectId channel = addTrack(client, {{"type", "audio"}});
	const ObjectId other = addTrack(client, {{"type", "group"}});
	const ObjectId gain = insert(client, channel, "builtin:gainPan");
	const ObjectId eq = insert(client, other, "builtin:eq");
	setParameter(client, channel, gain, g_gain, -3.0);
	run(client, "plugin.set", {{"slot", gain}, {"bypass", true}, {"active", false}});

	// Onto another channel: the effect there moves down one slot.
	events(client);
	const Json made = run(client, "plugin.copy", {{"slot", gain}, {"channel", other}, {"index", 0}}).at("slot");
	CHECK(events(client) == std::vector<std::string>{"channel.changed", "plugin.added"});
	const auto id = made.at("id").get<ObjectId>();
	CHECK(slotIds(client, other) == std::vector<ObjectId>{id, eq});
	CHECK(slotIds(client, channel) == std::vector<ObjectId>{gain});
	CHECK(made.at("plugin") == "builtin:gainPan");
	CHECK(made.at("bypass") == true);
	CHECK(made.at("active") == false);
	CHECK(parameterValue(client, other, id, g_gain) == -3.0);
	CHECK(run(client, "history.get").at("steps").back().at("action") == "Copy plugin");

	// The copy has settings of its own.
	setParameter(client, other, id, g_gain, 6.0);
	run(client, "plugin.set", {{"slot", id}, {"bypass", false}});
	CHECK(parameterValue(client, channel, gain, g_gain) == -3.0);
	CHECK(run(client, "plugin.get", {{"slot", gain}}).at("slot").at("bypass") == true);
	for (int i = 0; i < 3; ++i)
		run(client, "history.undo");
	CHECK(slotIds(client, other) == std::vector<ObjectId>{eq}); // one step

	// On its own channel, without a channel given, and onto an output bus.
	const auto below = run(client, "plugin.copy", {{"slot", gain}, {"index", 1}}).at("slot").at("id").get<ObjectId>();
	CHECK(slotIds(client, channel) == std::vector<ObjectId>{gain, below});
	run(client, "plugin.copy", {{"slot", gain}, {"channel", main}, {"index", 0}});
	CHECK(slotIds(client, main).size() == 1);

	// Refused without a change.
	const ObjectId midi = addTrack(client, {{"type", "midi"}});
	CHECK_THAT(
		reject(client, "plugin.copy", {{"slot", gain}, {"channel", midi}, {"index", 0}}), ContainsSubstring("MIDI"));
	reject(client, "plugin.copy", {{"slot", gain}, {"index", 3}});
	reject(client, "plugin.copy", {{"slot", 999999}, {"index", 0}});
	while (slotIds(client, other).size() < 16)
		insert(client, other, "builtin:eq");
	CHECK_THAT(reject(client, "plugin.copy", {{"slot", gain}, {"channel", other}, {"index", 0}}),
		ContainsSubstring("at most 16"));
}

TEST_CASE("a split that would close a loop goes off when its slot moves", "[unit]")
{
	Engine engine;
	Client client(engine);
	const ObjectId channel = addTrack(client, {{"type", "audio"}});
	const ObjectId other = addTrack(client, {{"type", "audio"}});
	const ObjectId left = addTrack(client, {{"type", "audio"}, {"format", "mono"}});
	const ObjectId right = addTrack(client, {{"type", "audio"}, {"format", "mono"}});
	const ObjectId gain = insert(client, channel, "builtin:gainPan");
	run(client, "plugin.set", {{"slot", gain}, {"split", {{"left", left}, {"right", right}}}});
	const auto moveTo = [&](ObjectId owner)
	{
		return run(client, "plugin.move", {{"slot", gain}, {"channel", owner}, {"index", 0}})
			.at("slot")
			.contains("split");
	};
	CHECK(moveTo(other));
	CHECK(!moveTo(left));
	run(client, "history.undo");
	CHECK(!moveTo(bus(client, "output")));
	run(client, "history.undo");
	CHECK(run(client, "plugin.get", {{"slot", gain}}).at("slot").contains("split"));
}

TEST_CASE("the order of a channel's inserts after a move is the one that plays", "[integration]")
{
	Engine engine;
	Client client(engine);
	monitorSine(client, 1, -6.0);
	const ObjectId channel = run(client, "project.get").at("channels").at(0).at("id").get<ObjectId>();
	const ObjectId gain = insert(client, channel, "builtin:gainPan");
	const ObjectId limiter = insert(client, channel, "builtin:limiter");
	waitForPlugin(client, gain);
	waitForPlugin(client, limiter);
	setParameter(client, channel, gain, g_gain, 6.0);
	setParameter(client, channel, limiter, g_limiterCeiling, -12.0);
	CHECK_THAT(peakDb(client), WithinAbs(-12.0, 0.5)); // limited last
	run(client, "plugin.move", {{"slot", gain}, {"index", 1}});
	CHECK_THAT(peakDb(client), WithinAbs(-6.0, 0.5)); // the gain after the limiter
	const ObjectId copied =
		run(client, "plugin.copy", {{"slot", limiter}, {"index", 2}}).at("slot").at("id").get<ObjectId>();
	waitForPlugin(client, copied);
	CHECK_THAT(peakDb(client), WithinAbs(-12.0, 0.5));
}
