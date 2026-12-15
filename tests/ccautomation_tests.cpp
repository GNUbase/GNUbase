// SPDX-License-Identifier: GPL-3.0-or-later
// MIDI controller automation (#2502, reference manual pp. 1183-1185): the CC Automation Setup settings, and controller
// data from a record-enabled track's MIDI input that it writes as automation or records into its MIDI part, by the
// record destination on conflict. The audio thread queues the input lock-free for the command thread.
#include "engine/document/document.h"
#include "engine/engine.h"
#include "engine/settings/usersettings.h"
#include "platform/audio/device.h"
#include "testutils/testutils.h"

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <fstream>
#include <optional>
#include <string>
#include <utility>
#include <variant>
#include <vector>

using namespace gnubase::engine;
using Catch::Matchers::ContainsSubstring;

namespace
{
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

	Json message(int64_t position, std::vector<int> bytes)
	{
		return {{"position", position}, {"bytes", std::move(bytes)}};
	}

	// Waits for the event, null after 10 s.
	Json waitFor(Client& client, const std::string& name)
	{
		const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
		while (std::chrono::steady_clock::now() < deadline)
		{
			const std::optional<Message> next = client.wait(std::chrono::milliseconds(50));
			const auto* event = next ? std::get_if<Event>(&*next) : nullptr;
			if (event != nullptr && event->name == name)
				return event->data;
		}
		return nullptr;
	}

	// A record-enabled instrument track on the dummy device: its MIDI input records, and while it writes automation
	// the controller destination setting decides where a controller goes.
	struct Setup
	{
		explicit Setup(bool writeAutomation)
		{
			run(client, "audio.setDevice", {{"blockSize", 64}, {"inputChannels", 0}, {"captureSeconds", 1}});
			const Json added = run(client, "track.add", {{"type", "instrument"}, {"timeBase", "linear"}});
			track = added.at("track").at("id").get<ObjectId>();
			channel = added.at("channel").at("id").get<ObjectId>();
			run(client, "channel.set", {{"channel", channel}, {"instrument", "noteProbe"}, {"recordEnable", true}});
			if (writeAutomation)
				run(client, "track.set", {{"track", track}, {"writeAutomation", true}});
		}

		void inject(std::vector<Json> messages)
		{
			run(client, "midi.inject", {{"channel", channel}, {"messages", std::move(messages)}});
		}

		// Stops and renders on until the input that still came has arrived.
		void stop()
		{
			run(client, "transport.stop");
			run(client, "audio.render", {{"frames", 640}});
		}

		// Stops and waits until the recording is in the project.
		void stopAndWait()
		{
			stop();
			REQUIRE(waitFor(client, "recording.added").is_object());
		}

		std::vector<Json> parts()
		{
			const Json project = run(client, "project.get");
			std::vector<Json> result;
			for (const Json& part : project.at("midiParts"))
				if (part.at("track") == track)
					result.push_back(part);
			return result;
		}

		Engine engine;
		Client client{engine};
		ObjectId track = 0;
		ObjectId channel = 0;
	};

	// The lane of a controller on a track, or null.
	Json controllerLane(Client& client, ObjectId track, int controller)
	{
		const Json all = run(client, "automationLane.list");
		for (const Json& lane : all.at("lanes"))
			if (lane.at("track") == track && lane.at("target").at("type") == "controller" &&
				lane.at("target").at("number") == controller)
				return lane;
		return nullptr;
	}
}

TEST_CASE("CC Automation Setup settings have their defaults and are changed without an undo step", "[unit]")
{
	Engine engine;
	Client client{engine};
	Json defaults = run(client, "ccAutomation.get");
	CHECK(defaults.at("recordDestinationOnConflict") == "midiPart");
	CHECK(defaults.at("globalMergeMode") == "replace1PartRange");
	CHECK(defaults.at("controllers").empty());

	run(client, "ccAutomation.set",
		{{"recordDestinationOnConflict", "automationTrack"}, {"globalMergeMode", "average"},
			{"controllers",
				{{{"controller", 1}, {"recordDestination", "automationTrack"}, {"mergeMode", "modulation"}}}}});
	const Json changed = run(client, "ccAutomation.get");
	CHECK(changed.at("recordDestinationOnConflict") == "automationTrack");
	CHECK(changed.at("globalMergeMode") == "average");
	REQUIRE(changed.at("controllers").size() == 1);
	CHECK(changed.at("controllers")[0].at("controller") == 1);
	CHECK(changed.at("controllers")[0].at("recordDestination") == "automationTrack");
	CHECK(changed.at("controllers")[0].at("mergeMode") == "modulation");

	// Not part of undo: undo has nothing to do.
	CHECK(run(client, "history.get").at("steps").empty());

	// A global merge mode is one of the concrete modes; Use Global Settings is only an individual controller's.
	CHECK_THAT(reject(client, "ccAutomation.set", {{"globalMergeMode", "useGlobalSettings"}}),
		ContainsSubstring("globalMergeMode"));
	// Individual settings must name a controller from 0 to 127.
	CHECK_THAT(reject(client, "ccAutomation.set", {{"controllers", {{{"controller", 128}}}}}),
		ContainsSubstring("controller"));
	// Each controller is listed once: naming one twice is refused, and the settings stay as they were.
	const Json duplicates = {{{"controller", 2}, {"recordDestination", "midiPart"}, {"mergeMode", "average"}},
		{{"controller", 2}, {"recordDestination", "automationTrack"}, {"mergeMode", "modulation"}}};
	CHECK_THAT(reject(client, "ccAutomation.set", {{"controllers", duplicates}}), ContainsSubstring("controller 2"));
	CHECK(run(client, "ccAutomation.get") == changed);
}

TEST_CASE("editing.defaultCcAutomation refuses a controller listed twice", "[unit]")
{
	Engine engine;
	Client client{engine};
	const Json before = run(client, "settings.get", {{"key", "editing.defaultCcAutomation"}}).at("value");
	const Json duplicates = {{{"controller", 7}, {"recordDestination", "midiPart"}, {"mergeMode", "average"}},
		{{"controller", 7}, {"recordDestination", "automationTrack"}, {"mergeMode", "modulation"}}};
	CHECK_THAT(reject(client, "settings.set",
				   {{"key", "editing.defaultCcAutomation"},
					   {"value",
						   {{"recordDestinationOnConflict", "midiPart"}, {"globalMergeMode", "replace1PartRange"},
							   {"controllers", duplicates}}}}),
		ContainsSubstring("controller 7"));
	CHECK(run(client, "settings.get", {{"key", "editing.defaultCcAutomation"}}).at("value") == before);
}

TEST_CASE(
	"project.new falls back to the factory CC automation settings when the saved default is invalid", "[integration]")
{
	// Edited by hand, or from a build with a format this one doesn't know.
	const gnubase::test::TempDir dir;
	const Json duplicates = {{{"controller", 7}, {"recordDestination", "midiPart"}, {"mergeMode", "average"}},
		{{"controller", 7}, {"recordDestination", "automationTrack"}, {"mergeMode", "modulation"}}};
	std::ofstream(dir.path() / "settings.json") << Json{{"version", gnubase::engine::settings::userFormat().version},
		{"values",
			{{"editing.defaultCcAutomation",
				{{"recordDestinationOnConflict", "midiPart"}, {"globalMergeMode", "replace1PartRange"},
					{"controllers", duplicates}}}}}}.dump();
	Engine engine(gnubase::audio::makeBackends(), dir.path());
	Client client{engine};
	const Json factory = run(client, "ccAutomation.get");
	CHECK(factory.at("recordDestinationOnConflict") == "midiPart");
	CHECK(factory.at("globalMergeMode") == "replace1PartRange");
	CHECK(factory.at("controllers").empty());
	run(client, "project.new");
	CHECK(run(client, "ccAutomation.get") == factory);
}

TEST_CASE("CC Automation Setup settings can be saved as defaults and loaded into a project", "[integration]")
{
	const gnubase::test::TempDir dir;
	Json custom = nullptr;
	{
		Engine engine(gnubase::audio::makeBackends(), dir.path());
		Client client{engine};
		const Json factory = run(client, "ccAutomation.get");
		CHECK(factory.at("recordDestinationOnConflict") == "midiPart");
		CHECK(factory.at("globalMergeMode") == "replace1PartRange");
		CHECK(factory.at("controllers").empty());

		// Without a saved default, Load Default gives the factory settings.
		run(client, "ccAutomation.set", {{"recordDestinationOnConflict", "automationTrack"}});
		CHECK(run(client, "ccAutomation.loadDefault") == factory);
		CHECK(run(client, "ccAutomation.get") == factory);

		run(client, "ccAutomation.set",
			{{"recordDestinationOnConflict", "automationTrack"}, {"globalMergeMode", "average"},
				{"controllers",
					{{{"controller", 11}, {"recordDestination", "midiPart"}, {"mergeMode", "modulation"}},
						{{"controller", 64}, {"recordDestination", "automationTrack"},
							{"mergeMode", "useGlobalSettings"}}}}});
		custom = run(client, "ccAutomation.get");
		CHECK(run(client, "ccAutomation.saveDefault") == custom);
		CHECK(run(client, "ccAutomation.get") == custom);
		CHECK(run(client, "history.get").at("steps").empty());

		run(client, "ccAutomation.set",
			{{"recordDestinationOnConflict", "midiPart"}, {"globalMergeMode", "modulation"},
				{"controllers", Json::array()}});
		CHECK(run(client, "ccAutomation.loadDefault") == custom);
		CHECK(run(client, "ccAutomation.get") == custom);
		CHECK(run(client, "history.get").at("steps").empty());
		run(client, "project.new");
		CHECK(run(client, "ccAutomation.get") == custom);
		CHECK(run(client, "settings.get", {{"key", "editing.defaultCcAutomation"}}).at("value") == custom);
	}
	{
		// The default is a user setting: the next start has it too.
		Engine engine(gnubase::audio::makeBackends(), dir.path());
		Client client{engine};
		CHECK(run(client, "settings.get", {{"key", "editing.defaultCcAutomation"}}).at("value") == custom);
		// The project the engine starts with gets the saved default too, as project.new gives it.
		CHECK(run(client, "ccAutomation.get") == custom);
		run(client, "project.new");
		CHECK(run(client, "ccAutomation.get") == custom);
	}
}

TEST_CASE("CC Automation Setup settings round-trip through the project file", "[integration]")
{
	Engine engine;
	Client client{engine};
	run(client, "ccAutomation.set",
		{{"recordDestinationOnConflict", "automationTrack"}, {"globalMergeMode", "modulation"},
			{"controllers",
				{{{"controller", 11}, {"recordDestination", "midiPart"}, {"mergeMode", "average"}},
					{{"controller", 64}, {"recordDestination", "automationTrack"},
						{"mergeMode", "useGlobalSettings"}}}}});
	const Json saved = run(client, "ccAutomation.get");

	const gnubase::test::TempDir dir;
	const std::string path = (dir.path() / "cc.dawproject").u8string();
	run(client, "project.save", {{"path", path}});
	run(client, "project.load", {{"path", path}});
	CHECK(run(client, "ccAutomation.get") == saved);
}

TEST_CASE("controller input goes to an automation track while the track records and writes automation", "[integration]")
{
	Setup setup(true);
	Client& client = setup.client;
	run(client, "ccAutomation.set", {{"recordDestinationOnConflict", "automationTrack"}});
	run(client, "transport.record");
	setup.inject({message(1000, {0xB0, 1, 127}), message(2000, {0xB0, 1, 0})});
	run(client, "audio.render", {{"frames", 4000}});
	// The audio thread queued the controllers; the command thread writes them onto the lane.
	run(client, "automation.writeInput");
	setup.stop();

	const Json lane = controllerLane(client, setup.track, 1);
	REQUIRE(lane.is_object());
	// The two written values, then the pass's punch out at the stop (latch keeps the last value).
	REQUIRE(lane.at("points").size() >= 2);
	CHECK(lane.at("points")[0].at("value").get<double>() == 1.0);
	CHECK(lane.at("points")[1].at("value").get<double>() == 0.0);
	// The controller didn't also go into a MIDI part.
	CHECK(setup.parts().empty());
}

TEST_CASE("controller input goes into the MIDI part when the record destination says so", "[integration]")
{
	Setup setup(true);
	Client& client = setup.client;
	run(client, "ccAutomation.set", {{"recordDestinationOnConflict", "midiPart"}});
	run(client, "transport.record");
	setup.inject({message(1000, {0xB0, 1, 100})});
	run(client, "audio.render", {{"frames", 4000}});
	run(client, "automation.writeInput");
	setup.stopAndWait();

	const std::vector<Json> parts = setup.parts();
	REQUIRE(parts.size() == 1);
	REQUIRE(parts[0].at("controllers").size() == 1);
	CHECK(parts[0].at("controllers")[0].at("type") == "controller");
	CHECK(parts[0].at("controllers")[0].at("number") == 1);
	CHECK_FALSE(controllerLane(client, setup.track, 1).is_object());
}

TEST_CASE("an individual controller setting picks the destination for its controller only", "[integration]")
{
	Setup setup(true);
	Client& client = setup.client;
	run(client, "ccAutomation.set",
		{{"recordDestinationOnConflict", "midiPart"},
			{"controllers", {{{"controller", 1}, {"recordDestination", "automationTrack"}}}}});
	run(client, "transport.record");
	setup.inject({message(1000, {0xB0, 1, 64}), message(1500, {0xB0, 7, 100})});
	run(client, "audio.render", {{"frames", 4000}});
	run(client, "automation.writeInput");
	setup.stopAndWait();

	// Controller 1 went to its automation track.
	const Json lane = controllerLane(client, setup.track, 1);
	REQUIRE(lane.is_object());
	REQUIRE(!lane.at("points").empty());
	const double written = lane.at("points")[0].at("value").get<double>();
	CHECK(written > 0.4);
	CHECK(written < 0.6);
	// Controller 7 went into the MIDI part.
	const std::vector<Json> parts = setup.parts();
	REQUIRE(parts.size() == 1);
	REQUIRE(parts[0].at("controllers").size() == 1);
	CHECK(parts[0].at("controllers")[0].at("number") == 7);
	CHECK_FALSE(controllerLane(client, setup.track, 7).is_object());
}

TEST_CASE("controller input writes no automation when the track doesn't write", "[integration]")
{
	Setup setup(false);
	Client& client = setup.client;
	run(client, "ccAutomation.set", {{"recordDestinationOnConflict", "automationTrack"}});
	run(client, "transport.record");
	setup.inject({message(1000, {0xB0, 1, 127})});
	run(client, "audio.render", {{"frames", 2000}});
	run(client, "automation.writeInput");
	setup.stop();

	CHECK_FALSE(controllerLane(client, setup.track, 1).is_object());
}

TEST_CASE("controller input keeps writing across cycle laps", "[integration]")
{
	Setup setup(true);
	Client& client = setup.client;
	run(client, "ccAutomation.set", {{"recordDestinationOnConflict", "automationTrack"}});
	run(client, "transport.set", {{"left", 0}, {"right", 2400}, {"cycle", true}});
	run(client, "transport.record");
	// One controller move per lap, at a value of its own.
	setup.inject({message(500, {0xB0, 1, 32}), message(2900, {0xB0, 1, 64}), message(5300, {0xB0, 1, 96})});
	run(client, "audio.render", {{"frames", 2400}});
	run(client, "automation.writeInput");
	run(client, "audio.render", {{"frames", 2400}});
	run(client, "automation.writeInput");
	run(client, "audio.render", {{"frames", 2400}});
	run(client, "automation.writeInput");
	setup.stop();

	const Json lane = controllerLane(client, setup.track, 1);
	REQUIRE(lane.is_object());
	// The last lap wrote: the laps after the first didn't leave the pass blocked as a held control.
	const bool written = std::any_of(lane.at("points").begin(), lane.at("points").end(),
		[](const Json& point) { return std::abs(point.at("value").get<double>() - (96.0 / 127.0)) < 0.01; });
	CHECK(written);
}

TEST_CASE("controller input punches out where playback stopped after the device reopens", "[integration]")
{
	Setup setup(true);
	Client& client = setup.client;
	run(client, "ccAutomation.set", {{"recordDestinationOnConflict", "automationTrack"}});
	// Cycle playback first: the transport keeps its lap count across a device reopen, the played positions restart
	// theirs.
	run(client, "transport.set", {{"left", 0}, {"right", 2400}, {"cycle", true}});
	run(client, "transport.play");
	run(client, "audio.render", {{"frames", 7200}});
	run(client, "transport.stop");
	// Reopening the device with another block size used to restart the played positions' lap count, so every pass the
	// stop punched out afterwards was taken for a pass the cycle had jumped out of, and ended at the right locator.
	run(client, "audio.setDevice", {{"blockSize", 128}, {"inputChannels", 0}, {"captureSeconds", 1}});
	run(client, "transport.set", {{"cycle", false}});
	run(client, "transport.record");
	setup.inject({message(500, {0xB0, 1, 127})});
	run(client, "audio.render", {{"frames", 2000}});
	run(client, "automation.writeInput");
	run(client, "transport.stop");
	run(client, "audio.render", {{"frames", 640}});

	const Json lane = controllerLane(client, setup.track, 1);
	REQUIRE(lane.is_object());
	bool atStop = false;
	bool atRight = false;
	for (const Json& point : lane.at("points"))
	{
		if (point.at("position") == 2000)
			atStop = true;
		if (point.at("position") == 2400)
			atRight = true;
	}
	// The latch pass ends where playback stopped, not at the right locator of the cycle that ran before.
	CHECK(atStop);
	CHECK(!atRight);
}

TEST_CASE("controller input after a locate isn't blocked as a held control", "[integration]")
{
	Setup setup(true);
	Client& client = setup.client;
	run(client, "ccAutomation.set", {{"recordDestinationOnConflict", "automationTrack"}});
	run(client, "transport.record");
	setup.inject({message(1000, {0xB0, 1, 32})});
	run(client, "audio.render", {{"frames", 2000}});
	run(client, "automation.writeInput");
	run(client, "transport.locate", {{"position", 10000}});
	setup.inject({message(2100, {0xB0, 1, 96})});
	run(client, "audio.render", {{"frames", 2000}});
	run(client, "automation.writeInput");
	setup.stop();

	const Json lane = controllerLane(client, setup.track, 1);
	REQUIRE(lane.is_object());
	const bool written = std::any_of(lane.at("points").begin(), lane.at("points").end(),
		[](const Json& point) { return std::abs(point.at("value").get<double>() - (96.0 / 127.0)) < 0.01; });
	CHECK(written);
}

TEST_CASE("controller input from just before a stop is written before the automation pass punches out", "[integration]")
{
	Setup setup(true);
	Client& client = setup.client;
	run(client, "ccAutomation.set", {{"recordDestinationOnConflict", "automationTrack"}});
	run(client, "transport.record");
	setup.inject({message(1000, {0xB0, 1, 127})});
	run(client, "audio.render", {{"frames", 2000}});
	// No automation.writeInput: the stop writes what waited before it punches the pass out.
	setup.stop();

	const Json lane = controllerLane(client, setup.track, 1);
	REQUIRE(lane.is_object());
	REQUIRE(!lane.at("points").empty());
	CHECK(lane.at("points")[0].at("value").get<double>() == 1.0);
}

TEST_CASE("controller input before the punch in isn't written as automation", "[integration]")
{
	Setup setup(true);
	Client& client = setup.client;
	run(client, "ccAutomation.set", {{"recordDestinationOnConflict", "automationTrack"}});
	run(client, "transport.set", {{"left", 2000}, {"right", 6000}, {"punchIn", true}});
	run(client, "transport.record");
	// 1990 lies in the block that crosses the punch in, but before recording runs.
	setup.inject({message(1990, {0xB0, 1, 127}), message(2100, {0xB0, 1, 64})});
	run(client, "audio.render", {{"frames", 4000}});
	run(client, "automation.writeInput");
	setup.stop();

	const Json lane = controllerLane(client, setup.track, 1);
	REQUIRE(lane.is_object());
	bool written = false;
	for (const Json& point : lane.at("points"))
	{
		CHECK(point.at("position").get<int64_t>() >= 2000);
		if (point.at("position") == 2100)
			written = std::abs(point.at("value").get<double>() - (64.0 / 127.0)) < 0.01;
	}
	CHECK(written);
}

TEST_CASE("a controller caught by the catch range before recording starts goes into the MIDI part", "[integration]")
{
	Setup setup(true);
	Client& client = setup.client;
	run(client, "settings.set", {{"key", "midi.recordCatchRange"}, {"value", 100.0}});
	run(client, "ccAutomation.set", {{"recordDestinationOnConflict", "automationTrack"}});
	// Played while stopped: the catch range takes it into the recording's start, which is the part, because the
	// automation capture only queues input while the transport records.
	setup.inject({message(500, {0xB0, 1, 100})});
	run(client, "audio.render", {{"frames", 1000}});
	run(client, "transport.record");
	run(client, "audio.render", {{"frames", 2000}});
	setup.stopAndWait();

	const std::vector<Json> parts = setup.parts();
	REQUIRE(parts.size() == 1);
	REQUIRE(parts[0].at("controllers").size() == 1);
	CHECK(parts[0].at("controllers")[0].at("number") == 1);
	CHECK_FALSE(controllerLane(client, setup.track, 1).is_object());
}

TEST_CASE("changing the record destination mid-take sends a controller to only one place", "[integration]")
{
	Setup setup(true);
	Client& client = setup.client;
	// midiPart by default: the first controller records into the part.
	run(client, "transport.record");
	setup.inject({message(1000, {0xB0, 1, 32})});
	run(client, "audio.render", {{"frames", 2000}});
	// Switching to the automation track mid-take moves the controllers after it there, and out of the part.
	run(client, "ccAutomation.set", {{"recordDestinationOnConflict", "automationTrack"}});
	setup.inject({message(3000, {0xB0, 1, 96})});
	run(client, "audio.render", {{"frames", 2000}});
	run(client, "automation.writeInput");
	setup.stopAndWait();

	const std::vector<Json> parts = setup.parts();
	REQUIRE(parts.size() == 1);
	REQUIRE(parts[0].at("controllers").size() == 1);
	CHECK(parts[0].at("controllers")[0].at("number") == 1);
	const Json lane = controllerLane(client, setup.track, 1);
	REQUIRE(lane.is_object());
	const bool written = std::any_of(lane.at("points").begin(), lane.at("points").end(),
		[](const Json& point) { return std::abs(point.at("value").get<double>() - (96.0 / 127.0)) < 0.01; });
	CHECK(written);
}

TEST_CASE("an automation.writeInput that writes nothing leaves the project unchanged", "[integration]")
{
	Setup setup(true);
	Client& client = setup.client;
	run(client, "ccAutomation.set", {{"recordDestinationOnConflict", "automationTrack"}});
	run(client, "transport.record");
	setup.inject({message(1000, {0xB0, 1, 127})});
	run(client, "audio.render", {{"frames", 2000}});
	setup.stop(); // writes the queued controller and punches the pass out, which modifies the project

	const Json before = run(client, "project.revision");
	REQUIRE(before.at("modified") == true);
	run(client, "automation.writeInput"); // the queue is empty now
	CHECK(run(client, "project.revision") == before);

	// Without a device at all, the queue is empty too.
	Engine engine;
	Client bare{engine};
	CHECK(run(bare, "project.revision").at("modified") == false);
	run(bare, "automation.writeInput");
	CHECK(run(bare, "project.revision").at("modified") == false);
}
