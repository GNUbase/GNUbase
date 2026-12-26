// SPDX-License-Identifier: GPL-3.0-or-later
// Input monitoring (#100): the monitor button, the automatic modes for record-enabled tracks, through the graph and
// through the device's direct monitoring.
#include "engine/document/document.h"
#include "engine/engine.h"
#include "testutils/testutils.h"

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

using Catch::Matchers::ContainsSubstring;
using gnubase::engine::Client;
using gnubase::engine::Engine;
using gnubase::engine::Json;
using gnubase::engine::ObjectId;
using gnubase::engine::Result;

namespace
{
	Json run(Client& client, const std::string& command, Json parameters = Json::object())
	{
		const Result result = client.call(command, std::move(parameters));
		INFO(command << " failed: " << result.error);
		REQUIRE(result.ok());
		return result.value;
	}

	std::string reject(Client& client, const std::string& command, Json parameters = Json::object())
	{
		const Result result = client.call(command, std::move(parameters));
		INFO(command << " succeeded: " << result.value.dump());
		REQUIRE(!result.ok());
		return result.error;
	}

	bool silent(const std::vector<float>& samples)
	{
		return std::all_of(samples.begin(), samples.end(), [](float sample) { return sample == 0.0f; });
	}

	// The dummy device with a sine on its inputs and an audio track on the main input bus, which every new audio
	// track gets.
	struct Setup
	{
		explicit Setup(bool direct = false, double frequency = 440.0)
		{
			run(client, "audio.setDevice",
				{{"blockSize", 64}, {"captureSeconds", 1}, {"directMonitoring", direct},
					{"input", {{"processor", "sine"}, {"parameters", {{"Frequency", frequency}, {"Level", 0.5}}}}}});
			channel = run(client, "track.add", {{"type", "audio"}}).at("channel").at("id").get<ObjectId>();
		}

		// Renders ten blocks and returns what the first output played.
		std::vector<float> render()
		{
			run(client, "audio.render", {{"frames", 640}});
			const Json samples =
				run(client, "audio.capture", {{"channel", 0}, {"start", rendered}, {"frames", 640}}).at("samples");
			rendered += 640;
			return samples.get<std::vector<float>>();
		}

		// Whether the track hears its input, after the block in which monitoring may glide in or out.
		bool hears()
		{
			const std::vector<float> samples = render();
			return !silent(std::vector<float>(samples.begin() + 64, samples.end()));
		}

		Engine engine;
		Client client{engine};
		ObjectId channel = 0;
		int64_t rendered = 0;
	};
}

TEST_CASE("the monitor button gates an audio track's input", "[integration]")
{
	Setup setup;
	Client& client = setup.client;
	CHECK(!setup.hears()); // a new track doesn't monitor

	Json channel = run(client, "channel.set", {{"channel", setup.channel}, {"monitor", true}}).at("channel");
	CHECK(channel.at("monitor") == true);
	CHECK(channel.at("recordEnable") == false);
	CHECK(setup.hears());
	run(client, "transport.play");
	CHECK(setup.hears());
	run(client, "transport.record");
	CHECK(setup.hears());
	run(client, "transport.stop");

	run(client, "channel.set", {{"channel", setup.channel}, {"monitor", false}});
	CHECK(!setup.hears());
}

TEST_CASE("each automatic monitoring mode monitors record-enabled tracks in its transport states", "[integration]")
{
	const bool direct = GENERATE(false, true);
	INFO((direct ? "direct monitoring" : "monitoring through the graph"));
	struct Mode
	{
		const char* name;
		std::array<bool, 3> hears; // stopped, playing, recording
	};
	for (const Mode& mode : {Mode{"manual", {false, false, false}}, Mode{"whileRecordEnabled", {true, true, true}},
			 Mode{"whileRecording", {false, false, true}}, Mode{"tapeMachine", {true, false, true}}})
	{
		INFO("mode " << mode.name);
		Setup setup(direct);
		Client& client = setup.client;
		run(client, "settings.set", {{"key", "audio.autoMonitoring"}, {"value", mode.name}});
		// state: 0 record-enabled, 1 neither button, 2 the monitor button too
		for (int state = 0; state < 3; ++state)
		{
			INFO("state " << state);
			run(client, "channel.set",
				{{"channel", setup.channel}, {"recordEnable", state != 1}, {"monitor", state == 2}});
			const auto expect = [&mode, state](size_t transport)
			{ return state == 2 || (state == 0 && mode.hears[transport]); };
			CHECK(setup.hears() == expect(0));
			run(client, "transport.play");
			CHECK(setup.hears() == expect(1));
			run(client, "transport.record");
			CHECK(setup.hears() == expect(2));
			run(client, "transport.record", {{"record", false}}); // punch out: plays on
			CHECK(setup.hears() == expect(1));
			run(client, "transport.stop");
			CHECK(setup.hears() == expect(0));
		}
	}
}

TEST_CASE("monitoring follows punching in and out at the locators and the stop after punch out", "[integration]")
{
	const bool direct = GENERATE(false, true);
	INFO((direct ? "direct monitoring" : "monitoring through the graph"));
	Setup setup(direct);
	Client& client = setup.client;
	run(client, "settings.set", {{"key", "audio.autoMonitoring"}, {"value", "whileRecording"}});
	run(client, "channel.set", {{"channel", setup.channel}, {"recordEnable", true}});
	run(client, "settings.set", {{"key", "audio.stopAfterPunchOut"}, {"value", true}});
	run(client, "transport.set", {{"left", 1280}, {"right", 2560}, {"punchIn", true}, {"punchOut", true}});
	run(client, "transport.play");
	CHECK(!setup.hears()); // 0 to 640
	CHECK(!setup.hears()); // 640 to 1280
	setup.render();        // punches in at 1280; direct monitoring switches when audio.render is done
	CHECK(run(client, "transport.get").at("recording") == true);
	CHECK(setup.hears()); // 1920 to 2560, punching out at the end
	setup.render();       // stops at its first block
	CHECK(run(client, "transport.get").at("playing") == false);
	CHECK(!setup.hears());
}

TEST_CASE("the automatic monitoring mode is a user setting, tape machine style by default", "[integration]")
{
	Setup setup;
	Client& client = setup.client;
	CHECK(run(client, "settings.get", {{"key", "audio.autoMonitoring"}}).at("value") == "tapeMachine");
	run(client, "channel.set", {{"channel", setup.channel}, {"recordEnable", true}});
	CHECK(setup.hears()); // stopped, record-enabled

	// A new mode applies at once, while the project stays as it is.
	run(client, "settings.set", {{"key", "audio.autoMonitoring"}, {"value", "manual"}});
	CHECK(!setup.hears());
	run(client, "settings.reset", {{"key", "audio.autoMonitoring"}});
	CHECK(setup.hears());
	CHECK_THAT(reject(client, "settings.set", {{"key", "audio.autoMonitoring"}, {"value", "always"}}),
		ContainsSubstring("audio.autoMonitoring"));
}

TEST_CASE("monitoring glides in and out over a block instead of clicking", "[integration]")
{
	Setup setup(false, 10.0); // almost constant: a hard switch would jump by up to the level
	Client& client = setup.client;
	setup.render();
	for (const bool monitor : {true, false})
	{
		run(client, "channel.set", {{"channel", setup.channel}, {"monitor", monitor}});
		const std::vector<float> samples = setup.render();
		float jump = 0.0f;
		for (size_t i = 1; i < samples.size(); ++i)
			jump = std::max(jump, std::abs(samples[i] - samples[i - 1]));
		CHECK(jump < 0.01f);
		CHECK(silent(std::vector<float>(samples.begin() + 64, samples.end())) == !monitor);
	}
}

TEST_CASE("monitor and record enable are track settings saved with the project", "[integration]")
{
	Engine engine;
	Client client(engine);
	const Json group = run(client, "track.add", {{"type", "group"}});
	CHECK_THAT(reject(client, "channel.set", {{"channel", group.at("channel").at("id")}, {"monitor", true}}),
		ContainsSubstring("only audio, MIDI and instrument tracks"));
	CHECK_THAT(reject(client, "channel.set", {{"channel", group.at("channel").at("id")}, {"recordEnable", true}}),
		ContainsSubstring("only audio, MIDI and instrument tracks"));

	const ObjectId channel = run(client, "track.add", {{"type", "audio"}}).at("channel").at("id").get<ObjectId>();
	run(client, "channel.set", {{"channel", channel}, {"monitor", true}, {"recordEnable", true}});
	const ObjectId midi = run(client, "track.add", {{"type", "midi"}}).at("channel").at("id").get<ObjectId>();
	run(client, "channel.set", {{"channel", midi}, {"recordEnable", true}, {"midiInput", "none"}});
	const gnubase::test::TempDir dir;
	const std::string file = (dir.path() / "monitoring.dawproject").u8string();
	run(client, "project.save", {{"path", file}});
	run(client, "project.new");
	run(client, "project.load", {{"path", file}});
	const Json channels = run(client, "project.get").at("channels");
	const auto loaded = std::find_if(
		channels.begin(), channels.end(), [channel](const Json& item) { return item.at("id") == channel; });
	REQUIRE(loaded != channels.end());
	CHECK(loaded->at("monitor") == true);
	CHECK(loaded->at("recordEnable") == true);
	const auto loadedMidi =
		std::find_if(channels.begin(), channels.end(), [midi](const Json& item) { return item.at("id") == midi; });
	REQUIRE(loadedMidi != channels.end());
	CHECK(loadedMidi->at("recordEnable") == true);
	CHECK(loadedMidi->at("monitor") == false);
	CHECK(loadedMidi->at("midiInput") == "none");
}

TEST_CASE("a directly monitored track whose mute automation mutes it is silent", "[integration]")
{
	Setup setup(true);
	Client& client = setup.client;
	run(client, "channel.set", {{"channel", setup.channel}, {"monitor", true}});
	CHECK(setup.hears());
	const ObjectId track = run(client, "project.get").at("tracks").at(0).at("id").get<ObjectId>();
	const auto lane = run(client, "automationLane.add", {{"track", track}, {"target", {{"type", "mute"}}}})
						  .at("lane")
						  .at("id")
						  .get<ObjectId>();
	const Json point =
		run(client, "automationPoint.add", {{"lane", lane}, {"points", {{{"position", 0}, {"value", 1.0}}}}})
			.at("points")
			.at(0);
	setup.render(); // the mute glides in over 5 ms
	CHECK(!setup.hears());
	run(client, "transport.play");
	CHECK(!setup.hears());
	run(client, "transport.stop");
	// The device can't follow the automation, so the track is monitored through the graph while it has some.
	run(client, "automationPoint.set", {{"lane", lane}, {"points", {{{"id", point.at("id")}, {"value", 0.0}}}}});
	CHECK(setup.hears());
	run(client, "automationLane.remove", {{"lane", lane}});
	CHECK(setup.hears());
}

namespace
{
	// The setup's track mono, on the main input bus whose left channel has no port and whose right one has the sine.
	ObjectId rightOnly(Setup& setup)
	{
		Client& client = setup.client;
		const auto input = run(client, "channel.set", {{"channel", setup.channel}, {"format", "mono"}})
							   .at("channel")
							   .at("input")
							   .get<ObjectId>();
		run(client, "bus.set", {{"bus", input}, {"ports", {"", "Input 2"}}});
		return input;
	}

	Json channelJson(Client& client, ObjectId id)
	{
		const Json channels = run(client, "project.get").at("channels");
		const auto found = std::find_if(
			channels.begin(), channels.end(), [id](const Json& channel) { return channel.at("id") == id; });
		REQUIRE(found != channels.end());
		return *found;
	}
}

TEST_CASE("a mono track monitors only the channel of a stereo input bus that it takes", "[integration]")
{
	const bool direct = GENERATE(false, true);
	CAPTURE(direct);
	Setup setup(direct);
	Client& client = setup.client;
	rightOnly(setup);
	run(client, "channel.set", {{"channel", setup.channel}, {"monitor", true}});
	if (!direct)
		CHECK(setup.hears()); // the whole bus, mixed down

	run(client, "channel.set", {{"channel", setup.channel}, {"inputChannel", 0}});
	setup.render(); // glides out
	CHECK(!setup.hears());
	run(client, "channel.set", {{"channel", setup.channel}, {"inputChannel", 1}});
	CHECK(setup.hears());
}

TEST_CASE("a mono track's input channel is undone, saved and kept while its bus has it", "[integration]")
{
	Setup setup;
	Client& client = setup.client;
	const ObjectId input = rightOnly(setup);
	const auto single = [&] { return channelJson(client, setup.channel).at("inputChannel"); };
	CHECK(single().is_null());
	const Json busses = run(client, "project.get").at("busses");
	for (const Json& bus : busses)
		if (bus.at("id") == input)
			CHECK(bus.at("speakers") == Json{"L", "R"});

	run(client, "channel.set", {{"channel", setup.channel}, {"input", input}, {"inputChannel", 1}});
	CHECK(single() == 1);
	run(client, "history.undo");
	CHECK(single().is_null());
	run(client, "history.redo");
	CHECK(single() == 1);

	// Saved with the project.
	const gnubase::test::TempDir dir;
	const std::string file = (dir.path() / "input.dawproject").u8string();
	run(client, "project.save", {{"path", file}});
	run(client, "project.new");
	run(client, "project.load", {{"path", file}});
	const Json loaded = run(client, "project.get").at("channels").at(0);
	CHECK(loaded.at("inputChannel") == 1);
	setup.channel = loaded.at("id").get<ObjectId>();

	// An input without a channel is the whole bus.
	run(client, "channel.set", {{"channel", setup.channel}, {"input", loaded.at("input")}});
	CHECK(single().is_null());

	// Only a channel that the bus has, and only on a mono track that records an input bus.
	const auto refused = [&](Json parameters)
	{
		parameters["channel"] = setup.channel;
		CHECK_THAT(reject(client, "channel.set", parameters), ContainsSubstring("inputChannel must be"));
	};
	refused({{"inputChannel", 2}});
	reject(client, "channel.set", {{"channel", setup.channel}, {"inputChannel", -1}});
	refused({{"input", 0}, {"inputChannel", 0}});
	refused({{"format", "stereo"}, {"inputChannel", 0}});
	const Json group = run(client, "track.add", {{"type", "group"}});
	refused({{"input", group.at("channel").at("id")}, {"inputChannel", 0}});

	// A stereo track takes the whole bus.
	run(client, "channel.set", {{"channel", setup.channel}, {"inputChannel", 1}});
	run(client, "channel.set", {{"channel", setup.channel}, {"format", "stereo"}});
	CHECK(single().is_null());
	run(client, "history.undo");
	CHECK(single() == 1);

	// The channel follows the bus: to a preset's bus at the same place if that one has it, and away with it.
	run(client, "bus.applyPreset", {{"direction", "input"}, {"name", "Stereo"}});
	CHECK(channelJson(client, setup.channel).at("input") != loaded.at("input"));
	CHECK(single() == 1);
	run(client, "bus.applyPreset", {{"direction", "input"}, {"name", "Mono"}});
	CHECK(channelJson(client, setup.channel).at("input") != 0);
	CHECK(single().is_null());
	run(client, "history.undo");
	CHECK(single() == 1);
	run(client, "bus.remove", {{"bus", channelJson(client, setup.channel).at("input")}});
	CHECK(channelJson(client, setup.channel).at("input") == 0);
	CHECK(single().is_null());
}

TEST_CASE("track.add and Q-Link set a mono track's input channel", "[integration]")
{
	Setup setup;
	Client& client = setup.client;
	const ObjectId input = rightOnly(setup);
	const Json added = run(client, "track.add", {{"type", "audio"}, {"format", "mono"}, {"inputChannel", 1}});
	CHECK(added.at("channel").at("input") == input);
	CHECK(added.at("channel").at("inputChannel") == 1);
	const auto stereo = run(client, "track.add", {{"type", "audio"}}).at("channel").at("id").get<ObjectId>();

	// The linked mono track takes the channel, the stereo one the bus.
	run(client, "channel.set",
		{{"channel", added.at("channel").at("id")}, {"input", input}, {"inputChannel", 0},
			{"quickLink", {setup.channel, stereo}}});
	CHECK(channelJson(client, setup.channel).at("inputChannel") == 0);
	CHECK(channelJson(client, stereo).at("input") == input);
	CHECK(channelJson(client, stereo).at("inputChannel").is_null());

	CHECK_THAT(reject(client, "track.add", {{"type", "marker"}, {"inputChannel", 0}}),
		ContainsSubstring("this track has no channel"));
}
