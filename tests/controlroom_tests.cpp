// SPDX-License-Identifier: GPL-3.0-or-later
// The control room (#191, reference manual pp. 520-532, docs/features/control-room.md): its monitors, phones, external
// inputs, talkback and cue channels, rendered offline sample by sample, and its commands.
#include "engine/document/document.h"
#include "engine/engine.h"
#include "platform/audio/device.h"
#include "testutils/testutils.h"

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <cmath>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

using namespace gnubase::engine;
using Catch::Matchers::ContainsSubstring;

namespace
{
	constexpr int64_t g_block = 64;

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

	double gain(double decibels)
	{
		return std::pow(10.0, decibels / 20.0);
	}

	// An audio track that monitors a sine from the dummy device's inputs, at -6 dB into the main mix on outputs 1 and
	// 2, with a control room that has a stereo monitor on outputs 3 and 4.
	class Studio
	{
	public:
		Studio()
		{
			run(client, "audio.setDevice",
				{{"blockSize", g_block}, {"inputChannels", 3}, {"outputChannels", 8}, {"captureSeconds", 1},
					{"input", {{"processor", "sine"}, {"parameters", {{"Frequency", 441.0}, {"Level", 0.5}}}}}});
			track = run(client, "track.add", {{"type", "audio"}}).at("channel").at("id").get<ObjectId>();
			run(client, "channel.set", {{"channel", track}, {"monitor", true}, {"volume", -6.0}});
			run(client, "controlRoom.addChannel", {{"type", "monitor"}, {"ports", {"Output 3", "Output 4"}}});
			run(client, "controlRoom.set", {{"enabled", true}});
			render(); // the control room glides in
			render();
		}

		Json set(Json parameters) { return run(client, "controlRoom.set", std::move(parameters)); }
		Json setChannel(Json parameters) { return run(client, "controlRoom.setChannel", std::move(parameters)); }

		void render()
		{
			run(client, "audio.render", {{"frames", g_block}});
			end += g_block;
		}

		// Renders a block in which gains may glide, then checks the next one: each output (from 1) plays the device's
		// input at the gain.
		void plays(const std::vector<std::pair<int, double>>& gains)
		{
			render();
			render();
			// What every device input has.
			const std::vector<float> input = sine();
			for (const auto& [output, expected] : gains)
			{
				INFO("output " << output << " at " << expected);
				const std::vector<float> samples = capture(output);
				size_t wrong = 0;
				for (size_t i = 0; i < samples.size(); ++i)
					wrong += std::abs(samples[i] - (input[i] * expected)) > 1e-5 ? 1 : 0;
				CHECK(wrong == 0);
			}
		}

		std::vector<float> capture(int output)
		{
			return run(
				client, "audio.capture", {{"channel", output - 1}, {"start", end - g_block}, {"frames", g_block}})
				.at("samples")
				.get<std::vector<float>>();
		}

		Engine engine;
		Client client{engine};
		ObjectId track = 0;
		int64_t end = 0;

	private:
		std::vector<float> sine() const
		{
			std::vector<float> samples;
			for (int64_t i = end - g_block; i < end; ++i)
				samples.push_back(static_cast<float>(
					0.5 * std::sin(2.0 * 3.14159265358979323846 * 441.0 * static_cast<double>(i) / 48000.0)));
			return samples;
		}
	};
}

TEST_CASE("the control room's level, dim and monitors play the main mix without touching it", "[integration]")
{
	Studio studio;
	const double mix = gain(-6.0);
	studio.plays({{1, mix}, {2, mix}, {3, mix}, {4, mix}, {5, 0.0}});
	studio.set({{"level", -6.0}});
	studio.plays({{1, mix}, {3, mix * gain(-6.0)}, {4, mix * gain(-6.0)}});
	studio.set({{"dim", true}, {"dimLevel", -20.0}});
	studio.plays({{1, mix}, {3, mix * gain(-26.0)}});
	studio.set({{"dim", false}, {"level", 0.0}, {"on", false}});
	studio.plays({{1, mix}, {3, 0.0}});

	// A change glides over a block instead of clicking: its first sample is still close to the old gain.
	studio.set({{"on", true}});
	studio.plays({{3, mix}});
	studio.set({{"on", false}});
	studio.render();
	const std::vector<float> gliding = studio.capture(3);
	const std::vector<float> steady = studio.capture(1);
	for (const size_t i : {size_t{0}, size_t{31}, size_t{63}})
		CHECK(std::abs(gliding[i] - (steady[i] * (1.0 - (static_cast<double>(i + 1) / 64.0)))) < 1e-5);

	// A second monitor, a mono one with its input gain and phase inverted, plays instead of the first; the stereo mix
	// folds into it at -3.01 dB a side.
	studio.set({{"on", true}});
	run(studio.client, "controlRoom.addChannel",
		{{"type", "monitor"}, {"name", "Small"}, {"format", "mono"}, {"ports", {"Output 5"}}});
	studio.setChannel({{"type", "monitor"}, {"number", 2}, {"gain", -3.0}, {"phase", true}});
	studio.plays({{3, mix}, {5, 0.0}});
	studio.set({{"monitor", 2}});
	studio.plays({{3, 0.0}, {5, -mix * gain(-3.0) * std::sqrt(2.0)}});

	// Monitors take their ports from the main mix, also those of a monitor that isn't selected.
	studio.setChannel({{"type", "monitor"}, {"number", 1}, {"ports", {"Output 1", "Output 2"}}});
	studio.plays({{1, 0.0}, {3, 0.0}});
	studio.set({{"monitor", 1}, {"level", -6.0}});
	studio.plays({{1, mix * gain(-6.0)}, {2, mix * gain(-6.0)}, {5, 0.0}});

	// Without the control room everything is as before.
	studio.set({{"enabled", false}});
	studio.plays({{1, mix}, {2, mix}, {3, 0.0}, {5, 0.0}});
}

TEST_CASE("the control room, the phones and the cue channels choose what they play", "[integration]")
{
	Studio studio;
	const double mix = gain(-6.0);
	run(studio.client, "cue.add", {{"format", "stereo"}, {"ports", {"Output 5", "Output 6"}}});
	run(studio.client, "channel.set",
		{{"channel", studio.track}, {"cueSends", {{{"cue", 1}, {"on", true}, {"preFader", true}, {"level", -3.0}}}}});
	run(studio.client, "controlRoom.addChannel", {{"type", "phones"}, {"ports", {"Output 7", "Output 8"}}});
	run(studio.client, "controlRoom.addChannel", {{"type", "external"}, {"ports", {"Input 1", "Input 2"}}});
	studio.setChannel({{"type", "external"}, {"gain", 2.0}, {"phase", true}});
	const double external = -gain(2.0);
	const double cue = gain(-3.0);
	studio.plays({{3, mix}, {5, cue}, {6, cue}, {7, mix}, {8, mix}});

	studio.set({{"source", "cue1"}});
	studio.setChannel({{"type", "phones"}, {"source", "external1"}, {"level", -6.0}});
	studio.setChannel({{"type", "cue"}, {"number", 1}, {"source", "mix"}, {"level", -1.0}});
	studio.plays({{1, mix}, {3, cue}, {5, mix * gain(-1.0)}, {7, external * gain(-6.0)}});
	studio.set({{"source", "external1"}});
	studio.setChannel({{"type", "cue"}, {"number", 1}, {"on", false}});
	studio.setChannel({{"type", "phones"}, {"on", false}});
	studio.plays({{1, mix}, {3, external}, {5, 0.0}, {7, 0.0}});

	// The phones have an input gain and phase of their own.
	studio.setChannel({{"type", "phones"}, {"on", true}, {"source", "mix"}, {"gain", -2.0}, {"phase", true}});
	studio.plays({{7, -mix * gain(-8.0)}, {8, -mix * gain(-8.0)}});

	// What played a removed input plays the main mix, and a cue mix that isn't there is silent.
	run(studio.client, "controlRoom.removeChannel", {{"type", "external"}});
	studio.plays({{3, mix}});
	studio.set({{"source", "cue2"}});
	studio.plays({{3, 0.0}});
}

TEST_CASE("the control room's levels wait for the graph with the channels they belong to", "[integration]")
{
	// Removing a channel moves the ones after it up; a block of the graph from before still has it in its place.
	Studio studio;
	const double mix = gain(-6.0);
	const auto across = [&](const std::string& type)
	{
		studio.engine.renderAcrossNextGraph(static_cast<uint64_t>(g_block));
		run(studio.client, "controlRoom.removeChannel", {{"type", type}, {"number", 1}});
		studio.end += g_block;
	};
	const auto same = [&](int output, int as, double factor)
	{
		const std::vector<float> samples = studio.capture(output);
		const std::vector<float> expected = studio.capture(as);
		size_t wrong = 0;
		for (size_t i = 0; i < samples.size(); ++i)
			wrong += std::abs(samples[i] - (expected[i] * factor)) > 1e-5 ? 1 : 0;
		INFO("output " << output);
		CHECK(wrong == 0);
	};
	run(studio.client, "controlRoom.addChannel", {{"type", "monitor"}, {"ports", {"Output 5", "Output 6"}}});
	studio.set({{"monitor", 2}});
	studio.plays({{1, mix}, {3, 0.0}, {5, mix}});
	across("monitor");
	same(3, 1, 0.0);
	same(5, 1, 1.0);
	studio.plays({{3, 0.0}, {5, mix}});

	// The first external input is silent, without ports.
	run(studio.client, "controlRoom.addChannel", {{"type", "external"}});
	run(studio.client, "controlRoom.addChannel", {{"type", "external"}, {"ports", {"Input 1", "Input 2"}}});
	studio.set({{"source", "external2"}});
	studio.plays({{1, mix}, {5, 1.0}});
	across("external");
	same(5, 1, 1.0 / mix);
	studio.plays({{5, 1.0}});
}

TEST_CASE("the talkback plays on the cue channels and turns the control room down", "[integration]")
{
	Studio studio;
	const double mix = gain(-6.0);
	run(studio.client, "cue.add", {{"format", "mono"}, {"ports", {"Output 5"}}});
	run(studio.client, "cue.add", {{"format", "mono"}, {"ports", {"Output 6"}}});
	CHECK_THAT(reject(studio.client, "controlRoom.set", {{"talk", true}}), ContainsSubstring("no talkback"));
	run(studio.client, "controlRoom.addChannel", {{"type", "talkback"}, {"ports", {"Input 3"}}});
	studio.setChannel({{"type", "cue"}, {"number", 1}, {"talkbackLevel", -4.0}, {"source", "mix"}});
	studio.setChannel({{"type", "cue"}, {"number", 2}, {"talkback", false}});
	const double mono = mix * std::sqrt(2.0); // the stereo mix in a mono cue mix
	studio.set({{"talkDim", -12.0}});
	studio.plays({{3, mix}, {5, mono}, {6, 0.0}});

	CHECK(studio.set({{"talk", true}}).at("talk") == true);
	studio.plays({{1, mix}, {3, mix * gain(-12.0)}, {5, mono + gain(-4.0)}, {6, 0.0}});
	studio.set({{"dimCues", true}});
	studio.plays({{5, (mono * gain(-12.0)) + gain(-4.0)}});

	// Auto Disable Talkback: silent while playing back, back when playback stops.
	studio.set({{"autoDisableTalkback", "playback"}});
	run(studio.client, "transport.play");
	studio.plays({{3, mix}, {5, mono}});
	studio.set({{"autoDisableTalkback", "recording"}});
	studio.plays({{3, mix * gain(-12.0)}});
	run(studio.client, "transport.stop");
	CHECK(studio.set({{"talk", false}}).at("talk") == false);
	studio.plays({{3, mix}, {5, mono}});
}

TEST_CASE("listening channels play in the control room and in the phones that listen", "[integration]")
{
	Studio studio;
	const double mix = gain(-6.0);
	run(studio.client, "controlRoom.addChannel", {{"type", "phones"}, {"ports", {"Output 7", "Output 8"}}});
	run(studio.client, "settings.set", {{"key", "audio.listenLevel"}, {"value", -3.0}});
	run(studio.client, "channel.set", {{"channel", studio.track}, {"listen", true}});
	// The mix is turned down to the listen dim, silence, except on its own ports and in the phones.
	studio.plays({{1, mix}, {3, mix * gain(-3.0)}, {7, mix}});
	studio.set({{"listen", false}});
	studio.setChannel({{"type", "phones"}, {"listen", true}});
	studio.plays({{1, mix}, {3, mix}, {7, mix * gain(-3.0)}});

	// The main mix's meter shows the mix, not what the monitors play.
	const auto metersMix = [&]
	{
		run(studio.client, "meter.reset");
		run(studio.client, "audio.render", {{"frames", 9600}});
		studio.end += 9600;
		const Json peak = run(studio.client, "meter.get").at("main").at("peak");
		REQUIRE(peak.size() == 2);
		REQUIRE(peak[0].is_number());
		CHECK(std::abs(peak[0].get<double>() - (20.0 * std::log10(0.5 * mix))) < 0.1);
	};
	studio.set({{"on", false}});
	studio.plays({{3, 0.0}});
	metersMix();

	// Also without a monitor, with the phones on the main mix's ports.
	run(studio.client, "controlRoom.removeChannel", {{"type", "monitor"}});
	studio.setChannel({{"type", "phones"}, {"listen", false}, {"level", -10.0}, {"ports", {"Output 1", "Output 2"}}});
	studio.plays({{1, mix * gain(-10.0)}, {2, mix * gain(-10.0)}, {3, 0.0}});
	metersMix();

	// And on ports that a direct routing switch lane of the main mix turns on.
	studio.setChannel({{"type", "phones"}, {"ports", {"Output 5", "Output 6"}}});
	ObjectId bus = 0;
	const Json project = run(studio.client, "project.get");
	for (const Json& each : project.at("busses"))
		if (each.at("mainMix") == true)
			bus = each.at("id").get<ObjectId>();
	run(studio.client, "bus.set",
		{{"bus", bus},
			{"directRouting",
				{{"routes",
					{{{"slot", 2}, {"format", "stereo"}, {"ports", {"Output 5", "Output 6"}}, {"active", true}}}}}}});
	const ObjectId lane =
		run(studio.client, "automationLane.add", {{"bus", bus}, {"target", {{"type", "directRoute"}, {"number", 1}}}})
			.at("lane")
			.at("id")
			.get<ObjectId>();
	run(studio.client, "automationPoint.add",
		{{"lane", lane}, {"points", {{{"position", 0}, {"value", 0.0}, {"shape", "step"}}}}});
	run(studio.client, "transport.play");
	metersMix();
	studio.plays({{1, 0.0}, {5, mix * gain(-10.0)}});
	run(studio.client, "transport.stop");
}

TEST_CASE("the control room's channels and settings belong to the user and survive a restart", "[integration]")
{
	const gnubase::test::TempDir dir;
	{
		Engine engine(gnubase::audio::makeBackends(), dir.path());
		Client client(engine);
		const Json fresh = run(client, "controlRoom.get");
		CHECK(fresh.at("enabled") == false);
		CHECK(fresh.at("source") == "mix");
		CHECK(fresh.at("cues").at("8").at("source") == "cue8");

		CHECK_THAT(reject(client, "controlRoom.set", {{"monitor", 1}}), ContainsSubstring("no monitor channel 1"));
		CHECK_THAT(reject(client, "controlRoom.addChannel", {{"type", "monitor"}, {"ports", {"A"}}}),
			ContainsSubstring("each of its 2 channels"));
		CHECK_THAT(reject(client, "controlRoom.addChannel", {{"type", "talkback"}, {"format", "stereo"}}),
			ContainsSubstring("is mono"));
		for (int number = 1; number <= 4; ++number)
			run(client, "controlRoom.addChannel", {{"type", "monitor"}});
		CHECK_THAT(reject(client, "controlRoom.addChannel", {{"type", "monitor"}}), ContainsSubstring("more channels"));
		run(client, "controlRoom.addChannel", {{"type", "phones"}, {"ports", {"P1", "P2"}}});
		run(client, "controlRoom.addChannel", {{"type", "external"}, {"name", "Tape"}});
		run(client, "controlRoom.addChannel", {{"type", "external"}});
		run(client, "controlRoom.addChannel", {{"type", "talkback"}, {"ports", {"Mic"}}});

		// Monitors share ports, but take them from the phones; another format drops them.
		run(client, "controlRoom.setChannel", {{"type", "monitor"}, {"number", 1}, {"ports", {"P1", "M"}}});
		Json room = run(client, "controlRoom.setChannel", {{"type", "monitor"}, {"number", 2}, {"ports", {"P1", "N"}}});
		CHECK(room.at("monitors")[0].at("ports") == Json{"P1", "M"});
		CHECK(room.at("phones")[0].at("ports") == Json{"", "P2"});
		room = run(client, "controlRoom.setChannel", {{"type", "monitor"}, {"number", 2}, {"format", "5.1"}});
		CHECK(room.at("monitors")[1].at("ports").empty());
		CHECK(room.at("monitors")[1].at("channels") == 6);

		CHECK_THAT(reject(client, "controlRoom.setChannel", {{"type", "monitor"}, {"number", 5}, {"gain", 1}}),
			ContainsSubstring("no monitor 5"));
		CHECK_THAT(reject(client, "controlRoom.setChannel", {{"type", "monitor"}, {"level", 1}}),
			ContainsSubstring("has no level"));
		CHECK_THAT(reject(client, "controlRoom.setChannel", {{"type", "cue"}, {"name", "Vocals"}}),
			ContainsSubstring("cue.set"));
		const Json missing = {{"gain", 1}, {"phase", true}, {"listen", true}};
		for (const auto& [name, value] : missing.items())
			CHECK(reject(client, "controlRoom.setChannel", {{"type", "cue"}, {name, value}}) ==
				"a cue channel has no " + name);

		// Removing a channel moves the ones after it up, with what names them.
		run(client, "controlRoom.set", {{"monitor", 4}, {"source", "external2"}});
		run(client, "controlRoom.setChannel", {{"type", "phones"}, {"source", "external1"}});
		run(client, "controlRoom.removeChannel", {{"type", "monitor"}, {"number", 1}});
		room = run(client, "controlRoom.removeChannel", {{"type", "external"}, {"number", 1}});
		CHECK(room.at("monitor") == 3);
		CHECK(room.at("source") == "external1");
		CHECK(room.at("externals")[0].at("name") == "External 2");
		CHECK(room.at("phones")[0].at("source") == "mix");
		CHECK_THAT(reject(client, "controlRoom.removeChannel", {{"type", "external"}, {"number", 2}}),
			ContainsSubstring("no external 2"));

		// The steps of a drag are heard and announced, but only the last one is written.
		const auto saved = [&]
		{ return run(client, "settings.get", {{"key", "audio.controlRoom"}}).at("value").at("level"); };
		run(client, "controlRoom.set", {{"level", -5.0}});
		run(client, "controlRoom.set", {{"level", -10.0}, {"save", false}});
		CHECK(gnubase::test::waitForEvent(
			client, "controlRoom.changed", [](const Json& event) { return event.at("level") == -10.0; }));
		CHECK(saved() == -5.0);
		CHECK(run(client, "controlRoom.get").at("level") == -10.0);
		run(client, "controlRoom.set", {{"level", -12.0}, {"talk", true}});
		CHECK(saved() == -12.0);
	}
	Engine engine(gnubase::audio::makeBackends(), dir.path());
	Client client(engine);
	const Json room = run(client, "controlRoom.get");
	CHECK(room.at("level") == -12.0);
	CHECK(room.at("monitors").size() == 3);
	CHECK(room.at("talk") == false); // nobody talks when GNUbase starts

	// The ports name the channels that use them, and a change of the setting itself counts too.
	run(client, "audio.setDevice", {{"inputChannels", 1}, {"outputChannels", 2}});
	run(client, "controlRoom.set", {{"enabled", true}});
	run(client, "controlRoom.setChannel", {{"type", "phones"}, {"ports", {"Output 2", ""}}});
	run(client, "controlRoom.setChannel", {{"type", "talkback"}, {"ports", {"Input 1"}}});
	const Json ports = run(client, "audio.ports");
	CHECK(ports.at("outputs")[0].at("controlRoom").empty());
	CHECK(ports.at("outputs")[1].at("controlRoom") == Json{"Phones"});
	CHECK(ports.at("inputs")[0].at("controlRoom") == Json{"Talkback"});
	run(client, "settings.set", {{"key", "audio.controlRoom"}, {"value", {{"enabled", true}, {"level", -1.0}}}});
	CHECK(gnubase::test::waitForEvent(
		client, "controlRoom.changed", [](const Json& event) { return event.at("level") == -1.0; }));
	CHECK(run(client, "controlRoom.get").at("monitors").empty());
}
