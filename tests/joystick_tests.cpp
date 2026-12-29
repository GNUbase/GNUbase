// SPDX-License-Identifier: GPL-3.0-or-later
// Joystick input for the surround panner (#194, reference manual pp. 831, 1087, docs/features/joystick.md): the
// connected joysticks and their Studio Setup switch, and the joystick moving the focused channel's surround panner
// while its trigger is held.
#include "engine/document/rendersnapshot.h"
#include "engine/engine.h"
#include "testutils/testutils.h"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <vector>

using namespace gnubase::engine;
using Catch::Approx;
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

	Json report(Client& client, const std::string& id = "stick-1", const std::string& name = "Flight Stick")
	{
		return run(client, "joystick.devices", {{"devices", Json::array({Json{{"id", id}, {"name", name}}})}});
	}

	Json channelOf(Client& client, ObjectId id)
	{
		const Json project = run(client, "project.get");
		for (const Json& each : project.at("channels"))
			if (each.at("id") == id)
				return each;
		return {};
	}

	// An audio track that plays into a 5.1 output bus, so that it has the surround panner.
	struct Surround
	{
		explicit Surround(Client& client)
		{
			const ObjectId bus = run(client, "bus.add", {{"direction", "output"}, {"name", "Room"}, {"format", "5.1"}})
									 .at("bus")
									 .at("id")
									 .get<ObjectId>();
			const Json added = run(client, "track.add", {{"type", "audio"}, {"name", "Source"}});
			track = added.at("track").at("id").get<ObjectId>();
			channel = added.at("channel").at("id").get<ObjectId>();
			run(client, "channel.set", {{"channel", channel}, {"output", bus}});
		}

		ObjectId track = 0;
		ObjectId channel = 0;
	};

	Json input(Client& client, bool trigger, double pan, double front, const std::string& device = "stick-1")
	{
		return run(
			client, "joystick.input", {{"device", device}, {"trigger", trigger}, {"pan", pan}, {"front", front}});
	}

	std::vector<ObjectId> writingLanes(Client& client)
	{
		const Json settings = run(client, "automation.get");
		std::vector<ObjectId> lanes;
		for (const Json& id : settings.at("writingLanes"))
			lanes.push_back(id.get<ObjectId>());
		return lanes;
	}

	std::vector<Json> pointsOf(Client& client, ObjectId track, ObjectId lane)
	{
		const Json listed = run(client, "automationLane.list", {{"track", track}});
		for (const Json& each : listed.at("lanes"))
			if (each.at("id").get<ObjectId>() == lane)
				return each.at("points").get<std::vector<Json>>();
		return {};
	}
}

TEST_CASE("joystick.list and joystick.set keep the connected joysticks and which are enabled", "[unit]")
{
	const gnubase::test::TempDir dir;
	{
		Engine engine(gnubase::audio::makeBackends(), dir.path());
		Client client(engine);
		const ObjectId track = run(client, "track.add", {{"type", "audio"}}).at("track").at("id").get<ObjectId>();

		// Nothing is reported yet, and an unknown joystick can't be switched or focused.
		const Json initial = run(client, "joystick.list");
		CHECK(initial.at("devices").empty());
		CHECK(initial.at("track").is_null());
		CHECK_THAT(
			reject(client, "joystick.set", {{"device", "stick-1"}, {"enabled", false}}), ContainsSubstring("stick-1"));
		CHECK_THAT(
			reject(client, "joystick.input", {{"device", "stick-1"}, {"trigger", true}}), ContainsSubstring("stick-1"));
		CHECK_THAT(reject(client, "joystick.focus", {{"track", 9999}}), ContainsSubstring("9999"));

		// A connected joystick is active by default; deactivating it keeps it in the list, flagged off.
		Json listed = report(client);
		REQUIRE(listed.at("devices").size() == 1);
		CHECK(listed.at("devices")[0] == Json{{"id", "stick-1"}, {"name", "Flight Stick"}, {"enabled", true}});
		CHECK(run(client, "joystick.set", {{"device", "stick-1"}, {"enabled", false}}).at("devices")[0].at("enabled") ==
			false);
		CHECK(run(client, "joystick.focus", {{"track", track}}).at("track") == track);
		CHECK_THAT(
			reject(client, "joystick.devices",
				{{"devices",
					Json::array({Json{{"id", "stick-1"}, {"name", "A"}}, Json{{"id", "stick-1"}, {"name", "B"}}})}}),
			ContainsSubstring("stick-1"));
	}

	// The deactivated joystick stays off in a new engine with the same settings folder; enabling it is kept too.
	{
		Engine engine(gnubase::audio::makeBackends(), dir.path());
		Client client(engine);
		// The connected joysticks are session state: the app reports them again, and the saved switch applies.
		CHECK(run(client, "joystick.list").at("devices").empty());
		Json listed = report(client, "stick-1", "Flight Stick");
		REQUIRE(listed.at("devices").size() == 1);
		CHECK(listed.at("devices")[0].at("enabled") == false);
		CHECK(run(client, "joystick.set", {{"device", "stick-1"}, {"enabled", true}}).at("devices")[0].at("enabled") ==
			true);
	}
	{
		Engine engine(gnubase::audio::makeBackends(), dir.path());
		Client client(engine);
		CHECK(report(client).at("devices")[0].at("enabled") == true);
	}
}

TEST_CASE(
	"a joystick moves the focused surround panner while its trigger is held, in one undo step per press", "[unit]")
{
	Engine engine(gnubase::audio::makeBackends());
	Client client(engine);
	Surround surround(client);
	const Json stereoAdded = run(client, "track.add", {{"type", "audio"}, {"name", "Stereo"}});
	const ObjectId stereoTrack = stereoAdded.at("track").at("id").get<ObjectId>();
	const ObjectId stereo = stereoAdded.at("channel").at("id").get<ObjectId>();
	const ObjectId midi =
		run(client, "track.add", {{"type", "midi"}, {"name", "MIDI"}}).at("track").at("id").get<ObjectId>();
	report(client);

	// Only a surround panner moves: without a focused track, on a stereo panner or on a MIDI channel nothing happens.
	const Json initial = channelOf(client, surround.channel);
	CHECK(initial.at("pan").get<double>() == Approx(0.0));
	CHECK(initial.at("surround").at("front").get<double>() == Approx(1.0));
	CHECK(input(client, true, 0.5, 0.25).at("applied") == false); // no focused track
	CHECK(input(client, false, 0.0, 0.0).at("applied") == false);
	run(client, "joystick.focus", {{"track", stereoTrack}});
	CHECK(input(client, true, 0.5, 0.25).at("applied") == false);
	CHECK(input(client, false, 0.0, 0.0).at("applied") == false);
	run(client, "joystick.focus", {{"track", midi}});
	CHECK(input(client, true, 0.5, 0.25).at("applied") == false);
	CHECK(input(client, false, 0.0, 0.0).at("applied") == false);
	const Json stereoBefore = channelOf(client, stereo);
	run(client, "joystick.focus", {{"track", stereoTrack}});
	CHECK(input(client, true, 0.5, 0.25).at("applied") == false);
	CHECK(input(client, false, 0.0, 0.0).at("applied") == false);
	CHECK(channelOf(client, stereo) == stereoBefore);

	// The focused surround channel moves with the joystick's position, and a second move while the trigger is held
	// stays in the same undo step with the first.
	run(client, "joystick.focus", {{"track", surround.track}});
	const size_t before = run(client, "history.get").at("position").get<size_t>();
	CHECK(input(client, true, 0.5, 0.25).at("applied") == true);
	Json channel = channelOf(client, surround.channel);
	CHECK(channel.at("pan").get<double>() == Approx(0.5));
	CHECK(channel.at("surround").at("front").get<double>() == Approx(0.25));
	// The same position again changes nothing and adds no undo step.
	CHECK(input(client, true, 0.5, 0.25).at("applied") == false);
	CHECK(run(client, "history.get").at("position").get<size_t>() == before + 1);
	CHECK(input(client, true, -0.5, 0.75).at("applied") == true);
	CHECK(run(client, "history.get").at("position").get<size_t>() == before + 1);
	channel = channelOf(client, surround.channel);
	CHECK(channel.at("pan").get<double>() == Approx(-0.5));
	CHECK(channel.at("surround").at("front").get<double>() == Approx(0.75));
	CHECK(input(client, false, 0.0, 0.0).at("applied") == false);
	CHECK(run(client, "history.get").at("position").get<size_t>() == before + 1);
	run(client, "history.undo");
	channel = channelOf(client, surround.channel);
	CHECK(channel.at("pan").get<double>() == Approx(0.0));
	CHECK(channel.at("surround").at("front").get<double>() == Approx(1.0));

	// A second press starts another undo step, also when the joystick was not moved in between.
	run(client, "history.redo");
	CHECK(input(client, true, 0.25, 0.5).at("applied") == true);
	CHECK(run(client, "history.get").at("position").get<size_t>() == before + 2);
	run(client, "history.undo");
	channel = channelOf(client, surround.channel);
	CHECK(channel.at("pan").get<double>() == Approx(-0.5));
	CHECK(channel.at("surround").at("front").get<double>() == Approx(0.75));

	// A deactivated joystick does nothing; positions outside the room are refused.
	CHECK(run(client, "joystick.set", {{"device", "stick-1"}, {"enabled", false}}).at("devices")[0].at("enabled") ==
		false);
	CHECK(input(client, true, 0.25, 0.5).at("applied") == false);
	CHECK(channelOf(client, surround.channel).at("pan").get<double>() == Approx(-0.5));
	CHECK_THAT(reject(client, "joystick.input", {{"device", "stick-1"}, {"trigger", true}, {"pan", 1.5}}),
		ContainsSubstring("pan"));
}

TEST_CASE("a joystick keeps the channel it pressed and releases that one when the focus changes", "[integration]")
{
	Engine engine(gnubase::audio::makeBackends());
	Client client(engine);
	run(client, "audio.setDevice", {{"blockSize", 64}});
	const ObjectId bus = run(client, "bus.add", {{"direction", "output"}, {"name", "Room"}, {"format", "5.1"}})
							 .at("bus")
							 .at("id")
							 .get<ObjectId>();
	const auto addSurround = [&](const std::string& name)
	{
		const Json added = run(client, "track.add", {{"type", "audio"}, {"name", name}, {"timeBase", "linear"}});
		const ObjectId track = added.at("track").at("id").get<ObjectId>();
		const ObjectId channel = added.at("channel").at("id").get<ObjectId>();
		run(client, "channel.set", {{"channel", channel}, {"output", bus}});
		return std::pair{track, channel};
	};
	const auto [firstTrack, firstChannel] = addSurround("First");
	const auto [secondTrack, secondChannel] = addSurround("Second");
	const auto addLane = [&](ObjectId track)
	{
		return run(client, "automationLane.add", {{"track", track}, {"target", {{"type", "pan"}}}, {"write", true}})
			.at("lane")
			.at("id")
			.get<ObjectId>();
	};
	const ObjectId firstLane = addLane(firstTrack);
	const ObjectId secondLane = addLane(secondTrack);
	report(client);
	run(client, "automation.set", {{"writeMode", "touch"}});
	run(client, "joystick.focus", {{"track", firstTrack}});
	run(client, "transport.play");
	run(client, "audio.render", {{"frames", 64}});

	// Pressing the trigger starts a write pass on the first track's pan lane.
	CHECK(input(client, true, 0.5, 0.25).at("applied") == true);
	run(client, "audio.render", {{"frames", 64}});
	CHECK(writingLanes(client) == std::vector<ObjectId>{firstLane});

	// The focus changes to the second track while the trigger is held: moves stay on the channel pressed.
	run(client, "joystick.focus", {{"track", secondTrack}});
	CHECK(input(client, true, -0.5, 0.75).at("applied") == true);
	CHECK(channelOf(client, firstChannel).at("pan").get<double>() == Approx(-0.5));
	CHECK(channelOf(client, firstChannel).at("surround").at("front").get<double>() == Approx(0.75));
	CHECK(channelOf(client, secondChannel).at("pan").get<double>() == Approx(0.0));
	CHECK(channelOf(client, secondChannel).at("surround").at("front").get<double>() == Approx(1.0));
	run(client, "audio.render", {{"frames", 64}});

	// Releasing the trigger punches out the first track's pass; the second track was never written.
	CHECK(input(client, false, 0.0, 0.0).at("applied") == false);
	CHECK(writingLanes(client).empty());
	CHECK(!pointsOf(client, firstTrack, firstLane).empty());
	CHECK(pointsOf(client, secondTrack, secondLane).empty());
	CHECK(channelOf(client, secondChannel).at("pan").get<double>() == Approx(0.0));
	CHECK(channelOf(client, secondChannel).at("surround").at("front").get<double>() == Approx(1.0));
	run(client, "transport.stop");
}
