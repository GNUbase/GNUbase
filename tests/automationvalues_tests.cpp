// SPDX-License-Identifier: GPL-3.0-or-later
// What the automation plays at the project cursor (#2874, reference manual pp. 871, 873): automation.values, its event,
// and the controls of the UI that follow it; and that the UI tells the engine when a control is let go (#2873, pp.
// 885, 894). Playback is driven offline: the dummy device isn't started, so audio.render advances it by exactly the
// frames given.
#include "engine/engine.h"
#include "testutils/testutils.h"
#include "ui/automation.h"
#include "ui/docking.h"
#include "ui/tracklist.h"
#include "uiapp.h"

#include <RmlUi/Core/Context.h>
#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <vector>

using namespace gnubase;
using Catch::Approx;
using engine::Json;

namespace
{
	Json run(engine::Client& client, const std::string& command, Json parameters = Json::object())
	{
		const engine::Result result = client.call(command, std::move(parameters));
		INFO(command << " failed: " << result.error);
		REQUIRE(result.ok());
		return result.value;
	}

	// A lane for a target of a track (or a bus, with key "bus") with points that play; its id.
	Json addLane(const std::function<Json(const std::string&, const Json&)>& call, const char* key, const Json& owner,
		const Json& target, const Json& points, bool write = false)
	{
		const Json lane =
			call("automationLane.add", {{key, owner}, {"target", target}, {"write", write}}).at("lane").at("id");
		call("automationPoint.add", {{"lane", lane}, {"points", points}});
		return lane;
	}

	Json point(int64_t position, double value, const char* shape = "linear")
	{
		return {{"position", position}, {"value", value}, {"shape", shape}};
	}

	// The value that automation.values has for a target of a channel or bus, or null.
	Json valueOf(const Json& values, const Json& target, const char* owner = "channel")
	{
		for (const Json& item : values.at("channels"))
			for (const Json& each : item.at("values"))
				if (item.contains(owner) && each.at("target") == target)
					return each.at("value");
		return nullptr;
	}

	Json volumeTarget()
	{
		return {{"type", "volume"}};
	}

	Json muteTarget()
	{
		return {{"type", "mute"}};
	}
}

TEST_CASE("automation.values gives what reading lanes play at the cursor and changes nothing", "[unit]")
{
	engine::Engine engine;
	engine::Client client(engine);
	std::mutex mutex;
	std::vector<Json> announced;
	const engine::Listener listener(engine,
		[&](const engine::Event& event)
		{
			const std::scoped_lock lock(mutex);
			if (event.name == "automation.values")
				announced.push_back(event.data);
		});
	const auto events = [&]
	{
		const std::scoped_lock lock(mutex);
		return announced.size();
	};
	const auto last = [&]
	{
		const std::scoped_lock lock(mutex);
		return announced.empty() ? Json{{"channels", Json::array()}} : announced.back();
	};
	run(client, "audio.setDevice", {{"blockSize", 64}});
	const Json track = run(client, "track.add", {{"type", "audio"}, {"timeBase", "linear"}}).at("track");
	const Json& channel = track.at("channel");
	CHECK(run(client, "automation.values").at("channels").empty());
	CHECK(events() == 0); // nothing plays, nothing to say
	const auto call = [&](const std::string& command, const Json& parameters)
	{ return run(client, command, parameters); };
	const auto add = [&](const Json& target, const Json& points)
	{ return addLane(call, "track", track.at("id"), target, points); };
	const Json volume = add(volumeTarget(), {point(4800, 0.0, "step"), point(9600, -12.0, "step")});
	add(muteTarget(), {point(0, 0.0, "step"), point(9600, 1.0, "step")});
	const Json gain = {{"type", "strip"}, {"parameter", 0}};
	add(gain, {point(0, 0.0), point(9600, 6.0)});
	run(client, "channel.set", {{"channel", channel}, {"volume", -30.0}});

	SECTION("the query and the event follow the cursor while stopped")
	{
		const Json history = run(client, "history.get");
		const Json project = run(client, "project.get");
		run(client, "transport.locate", {{"position", 9600}});
		const Json values = run(client, "automation.values");
		CHECK(valueOf(values, volumeTarget()).get<double>() == Approx(-12.0));
		CHECK(valueOf(values, muteTarget()) == 1.0);
		CHECK(valueOf(values, gain).get<double>() == Approx(6.0));
		CHECK(last() == values);
		// The channel's keys as project.get has them, with the played values.
		const Json shown = values.at("channels").at(0).at("shown");
		CHECK(values.at("channels").at(0).at("channel") == channel);
		CHECK(shown.at("volume").get<double>() == Approx(-12.0));
		CHECK(shown.at("mute") == true);
		CHECK(shown.at("pre").at("gain").get<double>() == Approx(6.0));
		CHECK(!shown.contains("pan"));
		// The project stays as it is.
		CHECK(run(client, "history.get") == history);
		CHECK(run(client, "project.get") == project);
		// A locate to where the values are the same says nothing.
		const size_t before = events();
		run(client, "transport.locate", {{"position", 12000}});
		CHECK(events() == before);
	}

	SECTION("a changed curve, a suspended lane and a gap are announced")
	{
		run(client, "transport.locate", {{"position", 6000}});
		CHECK(valueOf(last(), volumeTarget()).get<double>() == Approx(0.0).margin(1e-9));
		call("automationPoint.add", {{"lane", volume}, {"points", Json::array({point(5000, -3.0, "step")})}});
		CHECK(valueOf(last(), volumeTarget()).get<double>() == Approx(-3.0));
		run(client, "history.undo");
		CHECK(valueOf(last(), volumeTarget()).get<double>() == Approx(0.0).margin(1e-9));
		run(client, "automationLane.set", {{"lane", volume}, {"suspendRead", true}});
		CHECK(valueOf(last(), volumeTarget()) == nullptr);
		CHECK(valueOf(last(), muteTarget()) == 0.0);
		run(client, "automationLane.set", {{"lane", volume}, {"suspendRead", false}});
		run(client, "automation.set", {{"virginTerritory", true}});
		run(client, "transport.locate", {{"position", 100}}); // before the first point: the static value plays
		CHECK(valueOf(last(), volumeTarget()) == nullptr);
		run(client, "project.new");
		CHECK(last().at("channels").empty());
	}

	SECTION("automation.syncValues announces the values while it plays, without the command log")
	{
		run(client, "transport.locate", {{"position", 0}});
		run(client, "transport.play");
		run(client, "audio.render", {{"frames", 4800}});
		const size_t before = events();
		const Json log = run(client, "engine.commandLog").at("commands");
		run(client, "automation.syncValues");
		CHECK(events() == before + 1);
		CHECK(valueOf(last(), gain).get<double>() > 1.0);
		run(client, "automation.syncValues");
		CHECK(events() == before + 1);
		const Json commands = run(client, "engine.commandLog").at("commands");
		CHECK(std::none_of(commands.begin(), commands.end(),
			[](const Json& command) { return command.at("command") == "automation.syncValues"; }));
		run(client, "transport.stop");
	}

	SECTION("a running device announces the values as it plays")
	{
		add({{"type", "pan"}}, {point(0, -1.0), point(480000000, 1.0)}); // moves for hours
		run(client, "audio.start");
		run(client, "transport.play");
		double before = -1.0;
		for (int announcement = 0; announcement < 5; ++announcement)
		{
			// The first ones waiting are from before the lane, without its value.
			const auto next = test::waitForEvent(client, "automation.values",
				[&](const Json& data)
				{
					const Json value = valueOf(data, {{"type", "pan"}});
					return value.is_number() && value.get<double>() > before;
				});
			REQUIRE(next.has_value());
			before = valueOf(next.value_or(Json()), {{"type", "pan"}}).get<double>();
		}
		run(client, "transport.stop");
		run(client, "audio.stop");
	}

	SECTION("a VCA fader's volume isn't in the value of the channel it controls, and a bus has its own")
	{
		const Json bus = run(client, "project.get").at("busses").at(0).at("id");
		addLane(call, "bus", bus, gain, Json::array({point(0, -6.0)}));
		const Json other = run(client, "track.add", {{"type", "audio"}}).at("track").at("channel");
		const Json group = run(client, "linkGroup.add", {{"channels", {channel, other}}}).at("group").at("id");
		const Json vca = run(client, "track.add", {{"type", "vca"}}).at("track").at("channel");
		run(client, "linkGroup.set", {{"group", group}, {"vca", vca}});
		run(client, "channel.set", {{"channel", vca}, {"volume", -10.0}});
		run(client, "transport.locate", {{"position", 9600}});
		const Json values = run(client, "automation.values");
		CHECK(valueOf(values, volumeTarget()).get<double>() == Approx(-12.0));
		CHECK(valueOf(values, gain, "bus").get<double>() == Approx(-6.0));
	}
}

TEST_CASE("automation.release lets go of controls without a value", "[unit]")
{
	engine::Engine engine;
	engine::Client client(engine);
	run(client, "audio.setDevice", {{"blockSize", 64}});
	const Json track = run(client, "track.add", {{"type", "audio"}, {"timeBase", "linear"}}).at("track");
	const Json& channel = track.at("channel");
	addLane([&](const std::string& command, const Json& parameters) { return run(client, command, parameters); },
		"track", track.at("id"), volumeTarget(), Json::array({point(0, 0.0)}), true);
	const auto writing = [&] { return !run(client, "automation.get").at("writingLanes").empty(); };
	const auto release = [&](const Json& control)
	{
		run(client, "history.transaction",
			{{"description", "Change Volume"}, {"merge", "drag 1"},
				{"commands", {{{"command", "automation.release"}, {"parameters", {{"controls", {control}}}}}}}});
	};
	const auto drag = [&](double value)
	{
		run(client, "history.transaction",
			{{"description", "Change Volume"}, {"merge", "drag 1"},
				{"commands",
					{{{"command", "channel.set"}, {"parameters", {{"channel", channel}, {"volume", value}}}}}}});
	};
	const auto position = [&] { return run(client, "history.get").at("position").get<int64_t>(); };
	run(client, "transport.set", {{"left", 0}, {"right", 24000}, {"cycle", true}});
	run(client, "transport.play");
	run(client, "audio.render", {{"frames", 4800}});

	SECTION("in Touch mode the pass punches out and the curve returns, in the drag's undo step")
	{
		run(client, "automation.set", {{"writeMode", "touch"}});
		const int64_t before = position();
		drag(-12.0);
		run(client, "audio.render", {{"frames", 4800}});
		CHECK(writing());
		release({{"channel", channel}, {"pan", 0.0}}); // another control
		CHECK(writing());
		release({{"channel", channel}, {"volume", -99.0}}); // its value is ignored
		CHECK(!writing());
		CHECK(position() == before + 1);
		CHECK(run(client, "automation.values").at("channels").at(0).at("shown").at("volume").get<double>() ==
			Approx(0.0).margin(1e-9));
	}

	SECTION("in latch mode the pass goes on, and after a lap the lane writes again")
	{
		drag(-12.0);
		const Json history = run(client, "history.get");
		release({{"channel", channel}, {"target", volumeTarget()}});
		CHECK(run(client, "history.get") == history);
		CHECK(writing());
		run(client, "audio.render", {{"frames", 24000}});
		run(client, "automation.syncLaps");
		CHECK(!writing());
		drag(-6.0);
		CHECK(writing());
	}

	SECTION("a change with held false doesn't block the lane at the lap, as the generic remote's")
	{
		run(client, "parameter.set",
			{{"channel", channel}, {"target", volumeTarget()}, {"value", -12.0}, {"held", false}});
		CHECK(writing());
		run(client, "audio.render", {{"frames", 24000}});
		run(client, "parameter.set",
			{{"channel", channel}, {"target", volumeTarget()}, {"value", -6.0}, {"held", false}});
		CHECK(writing());
	}
	run(client, "transport.stop");
}

namespace
{
	// The app with a write-enabled linear audio track, in the lower zone's mixer.
	struct App
	{
		test::UiApp app{{1200, 684}};
		Json track;
		Json channel;
		std::string strip;
		std::string fader;

		App()
		{
			app.appUi().showProject();
			app.call("audio.setDevice", {{"blockSize", 64}});
			track = app.call("track.add", {{"type", "audio"}, {"timeBase", "linear"}}).at("track");
			channel = track.at("channel");
			track = track.at("id");
			app.appUi().docking().open("mixer");
			strip = "#lower-zone .mixer-channel[channel=" + channel.dump() + "]";
			fader = strip + " fader";
			REQUIRE(app.waitUntil([&] { return count(fader) == 1; }));
		}

		size_t count(const std::string& selector) { return app.ui().dom({}, selector, 0).at("elements").size(); }

		bool has(const std::string& selector, const std::string& name)
		{
			const Json found = app.ui().dom({}, selector, 0).at("elements");
			const Json names = found.at(0).value("classes", Json::array());
			return std::find(names.begin(), names.end(), name) != names.end();
		}

		Json lane(const Json& target, const Json& points, bool write = false)
		{
			return addLane([this](const std::string& command, const Json& parameters)
				{ return app.call(command, parameters); }, "track", track, target, points, write);
		}

		void render(int64_t frames) { app.call("audio.render", {{"frames", frames}}); }
		bool writing() { return !app.call("automation.get").at("writingLanes").empty(); }
	};
}

TEST_CASE("a fader dragged with the mouse punches out on release in Touch mode, and the curve returns", "[ui]")
{
	App f;
	f.lane(volumeTarget(), Json::array({point(0, 0.0)}), true);
	f.app.call("automation.set", {{"writeMode", "touch"}});
	const auto position = [&] { return f.app.call("history.get").at("position").get<int64_t>(); };
	const int64_t before = position();
	f.app.call("transport.play");
	f.render(4800);
	test::LateDrag drag(f.app, {}, f.fader);
	const double dragged = drag.move(5, 1);
	REQUIRE(dragged < -1.0);
	CHECK(f.writing());
	f.render(4800);
	drag.release(false);
	REQUIRE(f.app.waitUntil([&] { return !f.writing(); }));
	CHECK(position() == before + 1); // one undo step with its drag
	const Json points = f.app.call("automationLane.list", {{"track", f.track}}).at("lanes").at(0).at("points");
	CHECK(points.back().at("position") == 9600);
	CHECK(points.back().at("value") == 0.0);
	// And the fader shows the curve again, not the static value that the drag left.
	REQUIRE(f.app.waitUntil([&] { return test::controlValue(f.app, {}, f.fader) == Approx(0.0).margin(1e-3); }));
	f.app.call("transport.stop");
}

TEST_CASE("a fader let go before the cycle jumps writes again when touched in the next lap", "[ui]")
{
	App f;
	f.lane(volumeTarget(), Json::array({point(0, 0.0)}), true);
	f.app.call("transport.set", {{"left", 0}, {"right", 24000}, {"cycle", true}});
	f.app.call("transport.play");
	f.render(4800);
	const auto drag = [&](int direction)
	{
		test::LateDrag dragged(f.app, {}, f.fader);
		dragged.move(5, direction);
		dragged.release(false);
	};
	drag(1);
	REQUIRE(f.app.waitUntil([&] { return f.writing(); })); // latch: the pass goes on after the release
	f.render(24000);
	f.app.call("automation.syncLaps");
	CHECK(!f.writing());
	drag(-1);
	REQUIRE(f.app.waitUntil([&] { return f.writing(); }));
	// Also a wheel turn, whose gesture ends as the mouse leaves the fader, and a click on a button.
	f.lane(muteTarget(), Json::array({point(0, 0.0, "step")}), true);
	f.app.ui().wheel({}, {f.fader, 0, std::nullopt}, 0.0F, 1.0F);
	f.app.ui().click({}, {f.strip + " button[control=mute]", 0, std::nullopt}, ui::MouseButton::Left, 1, {});
	REQUIRE(f.app.waitUntil([&] { return f.app.call("automation.get").at("writingLanes").size() == 2; }));
	f.render(24000);
	f.app.call("automation.syncLaps");
	CHECK(!f.writing());
	f.app.ui().wheel({}, {f.fader, 0, std::nullopt}, 0.0F, 1.0F);
	f.app.ui().click({}, {f.strip + " button[control=mute]", 0, std::nullopt}, ui::MouseButton::Left, 1, {});
	REQUIRE(f.app.waitUntil([&] { return f.app.call("automation.get").at("writingLanes").size() == 2; }));
	f.app.call("transport.stop");
}

TEST_CASE("faders, knobs and buttons move with their lanes, during playback and after a locate", "[ui]")
{
	App f;
	f.app.appUi().docking().open("inspector");
	f.app.appUi().trackList()->select({f.track.get<uint64_t>()});
	const std::string field = ".inspector valuefield[control=volume]";
	const std::string listed = "#track-list button[control=mute]";
	REQUIRE(f.app.waitUntil([&] { return f.count(field) == 1; }));
	f.lane(volumeTarget(), {point(0, -6.0), point(9600, -6.0, "step"), point(9600, -20.0, "step")});
	f.lane({{"type", "pan"}}, {point(0, 0.0, "step"), point(9600, 0.5, "step")});
	f.lane(muteTarget(), {point(0, 0.0, "step"), point(9600, 1.0, "step")});
	const std::string pan = f.strip + " [param=pan]";
	const std::string mute = f.strip + " button[control=mute]";
	const auto shows = [&](double volume, double panned, bool muted)
	{
		return f.app.waitUntil(
			[&]
			{
				return test::controlValue(f.app, {}, f.fader) == Approx(volume).margin(1e-3) &&
					test::controlValue(f.app, {}, field) == Approx(volume).margin(1e-3) &&
					test::controlValue(f.app, {}, pan) == Approx(panned).margin(1e-3) &&
					f.has(mute, "checked") == muted && f.has(listed, "checked") == muted;
			});
	};
	CHECK(shows(-6.0, 0.0, false));
	f.app.call("transport.locate", {{"position", 9600}});
	CHECK(shows(-20.0, 0.5, true));
	f.app.call("transport.locate", {{"position", 0}});
	CHECK(shows(-6.0, 0.0, false));
	f.app.call("transport.play");
	f.render(9700);
	f.app.call("automation.syncValues"); // as the cue thread of a running device posts it
	CHECK(shows(-20.0, 0.5, true));

	// A drag starts from the value shown, not from the static one (0 dB), and keeps the mouse's while it goes on.
	test::LateDrag drag(f.app, {}, f.fader);
	const double dragged = drag.move(1, -1);
	CHECK(dragged > -20.0);
	CHECK(dragged < -15.0);
	f.app.call("transport.locate", {{"position", 100}});
	f.app.shell().step(std::chrono::milliseconds(0));
	CHECK(drag.value() == Approx(dragged).margin(1e-3));
	drag.release(false);
	f.app.call("transport.stop");
	f.app.call("transport.locate", {{"position", 100}});
	CHECK(shows(-6.0, 0.0, false));

	// Without its lanes reading, the static values show again.
	const Json lanes = f.app.call("automationLane.list", {{"track", f.track}}).at("lanes");
	for (const Json& lane : lanes)
		f.app.call("automationLane.set", {{"lane", lane.at("id")}, {"read", false}});
	CHECK(shows(dragged, 0.0, false));
}
