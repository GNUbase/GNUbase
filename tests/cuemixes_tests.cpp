// SPDX-License-Identifier: GPL-3.0-or-later
// Cue mixes: up to eight cue channels with a send on every audio channel (#1865, docs/features/control-room.md).
#include "engine/document/document.h"
#include "engine/document/serialize.h"
#include "engine/engine.h"
#include "testutils/testutils.h"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <functional>
#include <string>
#include <thread>
#include <utility>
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

	double gain(double decibels)
	{
		return std::pow(10.0, decibels / 20.0);
	}

	Json channelOf(Client& client, ObjectId id)
	{
		const Json project = run(client, "project.get");
		for (const Json& item : project.at("channels"))
			if (item.at("id") == id)
				return item;
		FAIL("no channel " << id);
	}

	Json cueSends(Json items)
	{
		return {{"cueSends", std::move(items)}};
	}

	// An audio track that monitors a sine from the dummy device's input and passes it to the main mix, with room for
	// cue mixes on further device outputs.
	class Cues
	{
	public:
		explicit Cues(int outputs, const std::string& format = {})
		{
			run(client, "audio.setDevice",
				{{"blockSize", 64}, {"inputChannels", 3}, {"outputChannels", outputs}, {"captureSeconds", 1},
					{"input", {{"processor", "sine"}, {"parameters", {{"Frequency", 441.0}, {"Level", 0.5}}}}}});
			Json parameters = {{"type", "audio"}};
			if (!format.empty())
				parameters["format"] = format;
			const Json added = run(client, "track.add", std::move(parameters));
			track = added.at("channel").at("id").get<ObjectId>();
			trackId = added.at("track").at("id").get<ObjectId>();
			if (format == "mono")
			{
				const Json input =
					run(client, "bus.add", {{"direction", "input"}, {"name", "Mono In"}, {"channels", 1}});
				set({{"input", input.at("bus").at("id")}});
			}
			set({{"monitor", true}});
		}

		Json set(Json parameters)
		{
			parameters["channel"] = track;
			return run(client, "channel.set", std::move(parameters)).at("channel");
		}

		Json addCue(const std::vector<std::string>& ports, const std::string& format = "stereo")
		{
			return run(client, "cue.add", {{"format", format}, {"ports", ports}}).at("cue");
		}

		std::vector<float> output(int channel, int64_t frames, int64_t start = 0)
		{
			return run(client, "audio.capture", {{"channel", channel}, {"start", start}, {"frames", frames}})
				.at("samples")
				.get<std::vector<float>>();
		}

		Engine engine;
		Client client{engine};
		ObjectId track = 0;   // the channel
		ObjectId trackId = 0; // its track, which owns the automation lanes
	};

	// The sine as the track alone passes it on.
	const std::vector<float>& sine()
	{
		static const std::vector<float> samples = []
		{
			Cues cues(2);
			run(cues.client, "audio.render", {{"frames", 4000}});
			return cues.output(0, 4000);
		}();
		return samples;
	}

	void checkGain(const std::vector<float>& output, const std::function<double(size_t)>& gainAt, int64_t offset = 0)
	{
		size_t wrong = 0;
		size_t first = 0;
		for (size_t i = 0; i < output.size(); ++i)
			if (std::abs(output[i] - (sine()[static_cast<size_t>(offset) + i] * gainAt(i))) > 1e-6 && wrong++ == 0)
				first = i;
		INFO(wrong << " wrong frames, the first at " << first << ": " << output[first] << " instead of "
				   << sine()[static_cast<size_t>(offset) + first] * gainAt(first));
		CHECK(wrong == 0);
	}

	void checkGain(const std::vector<float>& output, double constant, int64_t offset = 0)
	{
		checkGain(output, [constant](size_t) { return constant; }, offset);
	}

	// A cue send's level lane target: the cue mix's slot.
	Json cueLevel(int slot)
	{
		return {{"type", "cueSendLevel"}, {"number", slot}};
	}

	ObjectId addLane(Client& client, ObjectId track, const Json& target)
	{
		return run(client, "automationLane.add", {{"track", track}, {"target", target}})
			.at("lane")
			.at("id")
			.get<ObjectId>();
	}

	Json laneOf(Client& client, ObjectId track, ObjectId lane)
	{
		const Json listed = run(client, "automationLane.list", {{"track", track}});
		for (const Json& each : listed.at("lanes"))
			if (each.at("id") == lane)
				return each;
		FAIL("no lane " << lane);
	}

	// What a reading lane plays at the project cursor (automation.values), in its target's unit.
	double playedAt(Client& client, const Json& target)
	{
		const Json values = run(client, "automation.values");
		for (const Json& channel : values.at("channels"))
			for (const Json& each : channel.at("values"))
				if (each.at("target") == target)
					return each.at("value").get<double>();
		FAIL("nothing plays for " << target.dump());
	}

	// Waits until the transport has played past a position; false after test::g_waitTimeout.
	bool waitPast(Client& client, int64_t past)
	{
		const auto deadline = std::chrono::steady_clock::now() + gnubase::test::g_waitTimeout;
		while (run(client, "transport.get").at("position").get<int64_t>() <= past)
		{
			if (std::chrono::steady_clock::now() > deadline)
				return false;
			std::this_thread::sleep_for(std::chrono::milliseconds(2));
		}
		return true;
	}
}

TEST_CASE("eight cue mixes render their sends on their own hardware outputs", "[integration]")
{
	Cues cues(18);
	for (int slot = 1; slot <= 8; ++slot)
	{
		const int first = 3 + ((slot - 1) * 2);
		const Json cue = cues.addCue({"Output " + std::to_string(first), "Output " + std::to_string(first + 1)});
		CHECK(cue.at("slot") == slot);
		CHECK(cue.at("format") == "stereo");
	}
	Json items = Json::array();
	for (int slot = 1; slot <= 8; ++slot)
		items.push_back({{"cue", slot}, {"on", true}, {"level", -1.0 * (slot - 1)}});
	cues.set(cueSends(std::move(items)));
	run(cues.client, "audio.render", {{"frames", 1000}});
	for (int slot = 1; slot <= 8; ++slot)
	{
		const int channel = 2 + ((slot - 1) * 2);
		const double expected = gain(-1.0 * (slot - 1));
		INFO("cue mix " << slot);
		checkGain(cues.output(channel, 1000), expected);
		checkGain(cues.output(channel + 1, 1000), expected);
	}
	// The main mix still carries the track alone.
	checkGain(cues.output(0, 1000), 1.0);
	checkGain(cues.output(1, 1000), 1.0);
}

TEST_CASE("cue sends follow the fader or play before it, pan, and switch off", "[integration]")
{
	Cues cues(6);
	cues.addCue({"Output 3", "Output 4"});
	cues.addCue({"Output 5", "Output 6"});
	cues.set({{"volume", -20.0},
		{"cueSends",
			{{{"cue", 1}, {"on", true}, {"level", -6.0}, {"preFader", true}},
				{{"cue", 2}, {"on", true}, {"level", 0.0}, {"preFader", false}, {"pan", -1.0}}}}});
	run(cues.client, "audio.render", {{"frames", 1000}});
	checkGain(cues.output(2, 1000), gain(-6.0));
	checkGain(cues.output(3, 1000), gain(-6.0));
	checkGain(cues.output(4, 1000), gain(-20.0));
	checkGain(cues.output(5, 1000), 0.0);

	cues.set(cueSends({{{"cue", 1}, {"on", false}}, {{"cue", 2}, {"on", false}}}));
	run(cues.client, "audio.render", {{"frames", 1000}});
	checkGain(cues.output(2, 500, 1500), 0.0, 1500);
	checkGain(cues.output(4, 500, 1500), 0.0, 1500);

	// Muted, a pre-fader cue send still plays, while a post-fader one is silent.
	Cues muted(6);
	muted.addCue({"Output 3", "Output 4"});
	muted.addCue({"Output 5", "Output 6"});
	muted.set({{"mute", true},
		{"cueSends",
			{{{"cue", 1}, {"on", true}, {"level", -6.0}, {"preFader", true}},
				{{"cue", 2}, {"on", true}, {"preFader", false}}}}});
	run(muted.client, "audio.render", {{"frames", 1000}});
	checkGain(muted.output(2, 1000), gain(-6.0));
	checkGain(muted.output(3, 1000), gain(-6.0));
	checkGain(muted.output(4, 1000), 0.0);
	checkGain(muted.output(5, 1000), 0.0);
}

TEST_CASE("a mono channel's cue send pans with the project's pan law", "[integration]")
{
	Cues mono(4, "mono");
	mono.addCue({"Output 3", "Output 4"});
	mono.set(cueSends({{{"cue", 1}, {"on", true}, {"pan", -1.0}}}));
	run(mono.client, "audio.render", {{"frames", 1000}});
	checkGain(mono.output(2, 1000), 1.0);
	checkGain(mono.output(3, 1000), 0.0);
}

TEST_CASE("cue sends to a surround cue mix pan in the room", "[integration]")
{
	Cues mono(8, "mono");
	mono.addCue({"Output 3", "Output 4", "Output 5", "Output 6", "Output 7", "Output 8"}, "5.1");
	mono.set(cueSends(
		Json::array({{{"cue", 1}, {"on", true}, {"pan", -1.0}, {"surround", Json::object({{"front", -1.0}})}}})));
	run(mono.client, "audio.render", {{"frames", 1000}});
	checkGain(mono.output(6, 1000), 1.0); // Ls
	for (const int channel : {2, 3, 4, 5, 7})
		checkGain(mono.output(channel, 1000), 0.0);

	mono.set(cueSends(Json::array({{{"cue", 1}, {"surround", Json::object({{"front", 1.0}, {"rotation", 30.0}})}}})));
	run(mono.client, "audio.render", {{"frames", 1000}});
	checkGain(mono.output(2, 500, 1500), 1.0, 1500); // L
	checkGain(mono.output(6, 500, 1500), 0.0, 1500);
	const std::vector<float> left = mono.output(2, 2000, 0);
	const std::vector<float> rear = mono.output(6, 2000, 0);
	double most = 0.0;
	for (size_t i = 1; i < left.size(); ++i)
		most = std::max({most, static_cast<double>(std::abs(left[i] - left[i - 1])),
			static_cast<double>(std::abs(rear[i] - rear[i - 1]))});
	CHECK(most < 0.05); // the sine's steepest is 0.029; a jump from its peak would be 0.5

	const Json channel = channelOf(mono.client, mono.track);
	CHECK(channel.at("cueSends")[0].at("surround").at("front") == 1.0);
	CHECK(channel.at("cueSends")[0].at("surround").at("rotation") == 30.0);
	const Json saved = run(mono.client, "project.get");
	const Project roundTrip = projectFromJson(toJson(projectFromJson(saved)));
	const CueSend& send = roundTrip.channels.at(mono.track).cueSends[0];
	CHECK(send.surround.front == 1.0);
	CHECK(send.surround.rotation == 30.0);
	CHECK(send.pan == -1.0);
	run(mono.client, "history.undo");
	CHECK(channelOf(mono.client, mono.track).at("cueSends")[0].at("surround").at("front") == -1.0);
	CHECK_THAT(reject(mono.client, "channel.set",
				   {{"channel", mono.track}, {"cueSends", {{{"cue", 1}, {"surround", {{"height", 2.0}}}}}}}),
		ContainsSubstring("height"));
	CHECK_THAT(reject(mono.client, "channel.set",
				   {{"channel", mono.track}, {"cueSends", {{{"cue", 1}, {"surround", {{"bogus", 1.0}}}}}}}),
		ContainsSubstring("surround.bogus is not allowed"));

	// Its speakers are soloed, muted and disabled on their own (p. 829).
	mono.set(cueSends(Json::array({{{"cue", 1}, {"speakerStates", {{"Ls", {{"mute", true}}}}}}})));
	run(mono.client, "audio.render", {{"frames", 1000}});
	run(mono.client, "audio.render", {{"frames", 1000}});
	for (const int speaker : {2, 3, 4, 5, 6, 7})
		checkGain(mono.output(speaker, 500, 3500), 0.0, 3500);
	const Json muted = channelOf(mono.client, mono.track).at("cueSends")[0].at("speakerStates");
	CHECK(muted == Json{{"Ls", {{"solo", false}, {"mute", true}, {"disabled", false}}}});
	const Project again = projectFromJson(toJson(projectFromJson(run(mono.client, "project.get"))));
	CHECK(again.channels.at(mono.track).cueSends[0].speakers.at(Speaker::Ls) == SpeakerStates::Mute);
	run(mono.client, "history.undo");
	CHECK(!channelOf(mono.client, mono.track).at("cueSends")[0].contains("speakerStates"));
}

TEST_CASE("a cue send's pan change glides", "[integration]")
{
	Cues cues(4);
	cues.addCue({"Output 3", "Output 4"});
	cues.set(cueSends({{{"cue", 1}, {"on", true}, {"pan", -1.0}}}));
	run(cues.client, "audio.render", {{"frames", 1000}});
	cues.set(cueSends({{{"cue", 1}, {"pan", 1.0}}}));
	run(cues.client, "audio.render", {{"frames", 1000}});
	const std::vector<float> left = cues.output(2, 2000, 0);
	const std::vector<float> right = cues.output(3, 2000, 0);
	double most = 0.0;
	for (size_t i = 1; i < left.size(); ++i)
		most = std::max({most, static_cast<double>(std::abs(left[i] - left[i - 1])),
			static_cast<double>(std::abs(right[i] - right[i - 1]))});
	checkGain(cues.output(2, 300, 1600), 0.0, 1600);
	checkGain(cues.output(3, 300, 1600), 1.0, 1600);
	CHECK(most < 0.05); // the sine's steepest is 0.029; a jump from its peak would be 0.5
}

TEST_CASE("a cue send's speaker states glide its panner's gains", "[integration]")
{
	Cues mono(8, "mono");
	mono.addCue({"Output 3", "Output 4", "Output 5", "Output 6", "Output 7", "Output 8"}, "5.1");
	mono.set(cueSends(Json::array({{{"cue", 1}, {"on", true}, {"pan", -1.0}, {"surround", {{"front", -1.0}}}}})));
	run(mono.client, "audio.render", {{"frames", 4800}});
	checkGain(mono.output(6, 1000, 3000), 1.0, 3000); // Ls
	// Muting Ls takes its gain from 1 to 0 over 5 ms, not in one step (p. 829).
	mono.set(cueSends(Json::array({{{"cue", 1}, {"speakerStates", {{"Ls", {{"mute", true}}}}}}})));
	run(mono.client, "audio.render", {{"frames", 4800}});
	const std::vector<float> rear = mono.output(6, 3000, 4700);
	double most = 0.0;
	double peak = 0.0;
	for (size_t i = 0; i < rear.size(); ++i)
	{
		peak = std::max(peak, static_cast<double>(std::abs(rear[i])));
		if (i > 0)
			most = std::max(most, static_cast<double>(std::abs(rear[i] - rear[i - 1])));
	}
	INFO("peak " << peak << " step " << most);
	CHECK(peak > 0.1);
	CHECK(most < 0.05); // the sine's steepest is 0.029; a gain that jumped would step by 0.5
	const std::vector<float> after = mono.output(6, 3000, 7000);
	float loudest = 0.0f;
	for (const float sample : after)
		loudest = std::max(loudest, std::abs(sample));
	CHECK(loudest < 1e-4f);
}

TEST_CASE("cue.set clears ports that no longer fit a new format", "[integration]")
{
	Engine engine;
	Client client(engine);
	const Json added = run(client, "cue.add", {{"format", "stereo"}, {"ports", {"L", "R"}}}).at("cue");
	CHECK(added.at("ports") == Json::array({"L", "R"}));
	const Json mono = run(client, "cue.set", {{"slot", 1}, {"format", "mono"}}).at("cue");
	CHECK(mono.at("format") == "mono");
	CHECK(mono.at("ports").empty());
	CHECK(run(client, "cue.set", {{"slot", 1}, {"channels", 2}}).at("cue").at("ports").empty());
	run(client, "cue.set", {{"slot", 1}, {"format", "stereo"}, {"ports", {"L", "R"}}});
	CHECK(run(client, "cue.set", {{"slot", 1}, {"format", "stereo"}}).at("cue").at("ports") == Json::array({"L", "R"}));
	CHECK_THAT(
		reject(client, "cue.set", {{"slot", 1}, {"format", "mono"}, {"ports", {"L", "R"}}}), ContainsSubstring("port"));
}

TEST_CASE("cue mixes validate their commands, keep their settings across undo and round-trip", "[integration]")
{
	Engine engine;
	Client client(engine);
	const ObjectId track = run(client, "track.add", {{"type", "audio"}}).at("channel").at("id").get<ObjectId>();
	CHECK_THAT(reject(client, "cue.add", {{"format", "mono"}, {"ports", {"A", "B"}}}), ContainsSubstring("port"));
	for (int slot = 1; slot <= 8; ++slot)
	{
		const Json cue = run(client, "cue.add",
			{{"format", "stereo"}, {"ports", {"Cue L" + std::to_string(slot), "Cue R" + std::to_string(slot)}}})
							 .at("cue");
		CHECK(cue.at("slot") == slot);
		CHECK(cue.at("name") == "Cue " + std::to_string(slot));
	}
	CHECK_THAT(reject(client, "cue.add", {{"format", "stereo"}}), ContainsSubstring("eight"));
	CHECK_THAT(reject(client, "channel.set", {{"channel", track}, {"cueSends", Json::array({{{"cue", 9}}})}}),
		ContainsSubstring("cue"));

	Json sends = Json::array();
	sends.push_back({{"cue", 1}, {"on", true}, {"level", -6.0}, {"pan", 0.25}, {"preFader", true}});
	sends.push_back({{"cue", 2}, {"on", true}, {"level", 12.0}});
	run(client, "channel.set", {{"channel", track}, {"cueSends", std::move(sends)}});
	Json channel = channelOf(client, track);
	CHECK(channel.at("cueSends").size() == 8);
	CHECK(channel.at("cueSends")[0].at("on") == true);
	CHECK(channel.at("cueSends")[0].at("level") == -6.0);
	CHECK(channel.at("cueSends")[0].at("pan") == 0.25);
	CHECK(channel.at("cueSends")[0].at("preFader") == true);
	CHECK(channel.at("cueSends")[1].at("level") == 6.0); // clamped to the maximum volume
	CHECK_THAT(
		reject(client, "channel.set", {{"channel", track}, {"cueSends", Json::array({{{"cue", 1}, {"pan", 2.0}}})}}),
		ContainsSubstring("pan"));

	const Json saved = run(client, "project.get");
	const Json savedChannel = channelOf(client, track);
	run(client, "cue.set", {{"slot", 1}, {"name", "Vocals"}});
	CHECK(run(client, "project.get").at("cueMixes")[0].at("name") == "Vocals");
	run(client, "cue.remove", {{"slot", 2}});
	CHECK(run(client, "project.get").at("cueMixes").size() == 7);
	CHECK(channelOf(client, track).at("cueSends")[1].at("on") == false);
	run(client, "history.undo");
	CHECK(channelOf(client, track).at("cueSends")[1].at("on") == true);
	CHECK(run(client, "project.get").at("cueMixes")[1].at("slot") == 2);
	run(client, "history.undo");
	CHECK(run(client, "project.get").at("cueMixes")[0].at("name") == "Cue 1");

	const Project roundTrip = projectFromJson(toJson(projectFromJson(saved)));
	CHECK(roundTrip.cueMixes.size() == 8);
	for (size_t slot = 0; slot < roundTrip.cueMixes.size(); ++slot)
	{
		const CueMix& cue = roundTrip.cueMixes[slot];
		CHECK(cue.slot == slot + 1);
		CHECK(cue.name == "Cue " + std::to_string(slot + 1));
		CHECK(cue.ports.size() == 2);
	}
	const CueSend& send = roundTrip.channels.at(track).cueSends[0];
	CHECK(send.on);
	CHECK(send.level == -6.0);
	CHECK(send.pan == 0.25);
	CHECK(send.preFader);

	Json older = toJson(projectFromJson(saved));
	older.erase("cueMixes");
	for (Json& item : older.at("channels"))
		item.erase("cueSends");
	const Project loaded = projectFromJson(older);
	CHECK(loaded.cueMixes.empty());
	CHECK(loaded.channels.at(track).cueSends[0] == CueSend{});

	const gnubase::test::TempDir dir;
	const std::string file = (dir.path() / "cue-mixes.dawproject").u8string();
	run(client, "project.save", {{"path", file}});
	run(client, "project.new");
	run(client, "project.load", {{"path", file}});
	CHECK(run(client, "project.get").at("cueMixes") == saved.at("cueMixes"));
	const Json reloaded = channelOf(client, track);
	CHECK(reloaded.at("cueSends") == savedChannel.at("cueSends"));
}

TEST_CASE("audio.ports lists the ports of cue mixes and their missing ones", "[integration]")
{
	Cues cues(4);
	const Json before = run(cues.client, "audio.ports");
	CHECK(before.at("cueMixes") == Json::array());
	const Json first = cues.addCue({"Output 3", "Phones R"}).at("id");
	const Json second = cues.addCue({"Phones R", "Output 3"}).at("id");
	const Json both = cues.addCue({"Output 3", "Output 3"}).at("id");
	const Json none = cues.addCue({}).at("id");

	Json ports = run(cues.client, "audio.ports");
	CHECK(ports.at("cueMixes") ==
		Json::array(
			{{{"cue", first}, {"ports", {"Output 3", nullptr}}}, {{"cue", second}, {"ports", {nullptr, "Output 3"}}},
				{{"cue", both}, {"ports", Json::array({"Output 3", "Output 3"})}},
				{{"cue", none}, {"ports", {nullptr, nullptr}}}}));
	CHECK(ports.at("outputs")[2].at("cueMixes") == Json::array({first, second, both}));
	CHECK(ports.at("outputs")[2].at("busses") == Json::array());
	CHECK(ports.at("outputs")[0].at("cueMixes") == Json::array());
	CHECK(ports.at("missing") ==
		Json::array({{{"name", "Phones R"}, {"direction", "output"}, {"busses", Json::array()},
			{"cueMixes", Json::array({first, second})}}}));
	// Cue mixes aren't busses, and one without ports is silent on purpose.
	CHECK(ports.at("busses") == before.at("busses"));
	CHECK(ports.at("beyondDevice") == Json::array());
	CHECK(run(cues.client, "audio.setPort", {{"input", false}, {"name", "Output 3"}, {"showAs", "Phones"}})
			  .at("cueMixes") == Json::array({first, second, both}));

	// A bus that misses the same port shares its entry.
	const Json bus =
		run(cues.client, "bus.add", {{"direction", "output"}, {"ports", Json::array({"Phones R", "Output 4"})}})
			.at("bus")
			.at("id");
	ports = run(cues.client, "audio.ports");
	REQUIRE(ports.at("missing").size() == 1);
	CHECK(ports.at("missing")[0].at("busses") == Json::array({bus}));
	CHECK(ports.at("missing")[0].at("cueMixes") == Json::array({first, second}));
}

TEST_CASE("bus.remapPorts re-routes the missing ports of cue mixes on another device", "[integration]")
{
	Cues cues(6);
	const Json cue = cues.addCue({"Output 5", "Output 6"});
	cues.set(cueSends({{{"cue", 1}, {"on", true}, {"level", -6.0}}}));
	const gnubase::test::TempDir dir;
	const std::string file = (dir.path() / "cue-ports.dawproject").u8string();
	run(cues.client, "project.save", {{"path", file}});

	// The device it is opened on has four outputs: the cue mix keeps its port names and is silent.
	Cues smaller(4);
	run(smaller.client, "project.load", {{"path", file}});
	const Json missing = run(smaller.client, "audio.ports").at("missing");
	REQUIRE(missing.size() == 2);
	CHECK(missing[0].at("name") == "Output 5");
	CHECK(missing[1].at("name") == "Output 6");
	CHECK(missing[1].at("cueMixes") == Json::array({cue.at("id")}));

	const Json ports = {{"Output 5", "Output 3"}, {"Output 6", "Output 4"}};
	// Input ports of these names are other ports.
	CHECK(run(smaller.client, "bus.remapPorts", {{"direction", "input"}, {"ports", ports}}) ==
		Json{{"busses", Json::array()}, {"cueMixes", Json::array()}});
	Json remapped = cue;
	remapped["ports"] = {"Output 3", "Output 4"};
	CHECK(run(smaller.client, "bus.remapPorts", {{"direction", "output"}, {"ports", ports}}) ==
		Json{{"busses", Json::array()}, {"cueMixes", Json::array({remapped})}});
	CHECK(gnubase::test::waitForEvent(
		smaller.client, "cue.changed", [&remapped](const Json& data) { return data.at("cue") == remapped; }));
	CHECK(run(smaller.client, "audio.ports").at("missing") == Json::array());
	run(smaller.client, "audio.render", {{"frames", 1000}});
	checkGain(smaller.output(2, 1000), gain(-6.0));
	checkGain(smaller.output(3, 1000), gain(-6.0));

	run(smaller.client, "history.undo");
	CHECK(run(smaller.client, "project.get").at("cueMixes") == Json::array({cue}));
	CHECK(run(smaller.client, "audio.ports").at("missing").size() == 2);
}

TEST_CASE("cue.applyToSends applies the cue mix context menu's functions to the given channels' sends", "[integration]")
{
	Engine engine;
	Client client(engine);
	const ObjectId first = run(client, "track.add", {{"type", "audio"}}).at("channel").at("id").get<ObjectId>();
	const ObjectId second = run(client, "track.add", {{"type", "audio"}}).at("channel").at("id").get<ObjectId>();
	const ObjectId midi = run(client, "track.add", {{"type", "midi"}}).at("channel").at("id").get<ObjectId>();
	run(client, "cue.add", {{"name", "Cue A"}}); // slot 1
	run(client, "cue.add", {{"name", "Cue B"}}); // slot 2
	run(client, "channel.set",
		{{"channel", first}, {"volume", -10.0}, {"pan", -0.5},
			{"cueSends",
				{{{"cue", 1}, {"on", true}, {"level", -6.0}, {"pan", 0.25}, {"preFader", true}},
					{{"cue", 2}, {"on", true}, {"level", -3.0}}}}});
	run(client, "channel.set", {{"channel", second}, {"cueSends", Json::array({{{"cue", 1}, {"on", true}}})}});

	const auto sendOf = [&](ObjectId channel, size_t slot)
	{ return channelOf(client, channel).at("cueSends").at(slot); };

	// Validation: the channels and the action are required, the cue mix has to be there.
	CHECK_THAT(reject(client, "cue.applyToSends", {{"channels", Json::array()}, {"cue", 1}, {"action", "activate"}}),
		ContainsSubstring("channels"));
	CHECK_THAT(
		reject(client, "cue.applyToSends", {{"channels", Json::array({first})}, {"cue", 3}, {"action", "activate"}}),
		ContainsSubstring("slot 3"));
	CHECK_THAT(reject(client, "cue.applyToSends", {{"channels", Json::array({first})}, {"action", "activate"}}),
		ContainsSubstring("cue"));
	CHECK_THAT(
		reject(client, "cue.applyToSends", {{"channels", Json::array({12345})}, {"cue", 1}, {"action", "activate"}}),
		ContainsSubstring("channel"));
	CHECK_THAT(reject(client, "cue.applyToSends", {{"channels", Json::array({first})}, {"cue", 1}, {"action", "solo"}}),
		ContainsSubstring("action"));

	// Activate and deactivate switch the sends on and off, for one cue mix only; the MIDI channel is left alone.
	Json result = run(client, "cue.applyToSends",
		{{"channels", Json::array({first, second, midi})}, {"cue", 2}, {"action", "deactivate"}});
	CHECK(result.at("channels") == Json::array({first, second}));
	CHECK(sendOf(first, 1).at("on") == false);
	CHECK(sendOf(first, 0).at("on") == true);
	CHECK(sendOf(second, 1).at("on") == false);
	CHECK(channelOf(client, midi).at("cueSends").empty()); // a MIDI channel has none, and stays as it is
	run(client, "history.undo");
	CHECK(sendOf(first, 1).at("on") == true);

	// Reset: off, 0 dB, post-fader.
	run(client, "cue.applyToSends", {{"channels", Json::array({first})}, {"cue", 1}, {"action", "reset"}});
	CHECK(sendOf(first, 0).at("on") == false);
	CHECK(sendOf(first, 0).at("level") == 0.0);
	CHECK(sendOf(first, 0).at("preFader") == false);
	run(client, "history.undo");

	// Use Current Mix Levels copies the fader level and makes the send pre-fader; Use Current Pan Settings the pan.
	run(client, "cue.applyToSends",
		{{"channels", Json::array({first})}, {"allCues", true}, {"action", "useMixLevels"}});
	CHECK(sendOf(first, 0).at("level") == -10.0);
	CHECK(sendOf(first, 0).at("preFader") == true);
	CHECK(sendOf(first, 1).at("level") == -10.0);
	run(client, "cue.applyToSends", {{"channels", Json::array({first})}, {"cue", 1}, {"action", "usePanSettings"}});
	CHECK(sendOf(first, 0).at("pan") == -0.5);
	CHECK(sendOf(first, 1).at("pan") == 0.0); // only the one cue mix
	run(client, "history.undo");
	run(client, "history.undo");

	// Change Cue Sends Levels: relative adds to what is there, absolute sets it, both clamped like the fader.
	run(client, "cue.applyToSends",
		{{"channels", Json::array({first})}, {"cue", 1}, {"action", "changeLevels"}, {"level", -3.0},
			{"relative", true}});
	CHECK(sendOf(first, 0).at("level") == -9.0);
	run(client, "cue.applyToSends",
		{{"channels", Json::array({first})}, {"cue", 1}, {"action", "changeLevels"}, {"level", 100.0}});
	CHECK(sendOf(first, 0).at("level") == 6.0); // the project's maximum volume
	run(client, "cue.applyToSends",
		{{"channels", Json::array({first, second})}, {"allCues", true}, {"action", "changeLevels"}, {"level", -144.0},
			{"relative", true}});
	CHECK(sendOf(first, 0).at("level") == -138.0); // 6 dB, clamped from 100, moved down by 144
	CHECK(sendOf(second, 0).at("level") == -144.0);
	CHECK(sendOf(second, 1).at("level") == -144.0);
	run(client, "history.undo");
	run(client, "history.undo");
	run(client, "history.undo");
	CHECK(sendOf(first, 0).at("level") == -6.0);
	CHECK(sendOf(second, 1).at("level") == 0.0);
}

TEST_CASE("Cue Sends Bypass silences the channel's cue sends and round-trips", "[integration]")
{
	Cues cues(6);
	cues.addCue({"Output 3", "Output 4"});
	cues.addCue({"Output 5", "Output 6"});
	cues.set({{"cueSends",
		{{{"cue", 1}, {"on", true}, {"level", -6.0}, {"preFader", true}},
			{{"cue", 2}, {"on", true}, {"level", 0.0}}}}});
	CHECK(channelOf(cues.client, cues.track).at("cueSendsBypass") == false);
	run(cues.client, "audio.render", {{"frames", 1000}});
	checkGain(cues.output(2, 1000), gain(-6.0));
	checkGain(cues.output(4, 1000), 1.0);

	// Bypassed, both sends are silent, the pre-fader one too.
	cues.set({{"cueSendsBypass", true}});
	CHECK(channelOf(cues.client, cues.track).at("cueSendsBypass") == true);
	run(cues.client, "audio.render", {{"frames", 2000}});
	checkGain(cues.output(2, 500, 1500), 0.0, 1500);
	checkGain(cues.output(3, 500, 1500), 0.0, 1500);
	checkGain(cues.output(4, 500, 1500), 0.0, 1500);
	checkGain(cues.output(5, 500, 1500), 0.0, 1500);
	// The main mix still plays.
	checkGain(cues.output(0, 500, 1500), 1.0, 1500);

	// Undo brings the sends back, and the setting saves with the project.
	run(cues.client, "history.undo");
	CHECK(channelOf(cues.client, cues.track).at("cueSendsBypass") == false);
	cues.set({{"cueSendsBypass", true}});
	const gnubase::test::TempDir dir;
	const std::string file = (dir.path() / "cue-bypass.dawproject").u8string();
	run(cues.client, "project.save", {{"path", file}});

	// A project opened on another device keeps the bypass, and its cue sends stay silent.
	Cues loaded(6);
	run(loaded.client, "project.load", {{"path", file}});
	const Json loadedProject = run(loaded.client, "project.get");
	bool anyBypass = false;
	for (const Json& item : loadedProject.at("channels"))
		anyBypass = anyBypass || item.value("cueSendsBypass", false);
	CHECK(anyBypass);
	run(loaded.client, "audio.render", {{"frames", 1000}});
	checkGain(loaded.output(2, 500, 100), 0.0, 100);
	checkGain(loaded.output(4, 500, 100), 0.0, 100);

	// A MIDI channel has no cue sends to bypass.
	const ObjectId midi = run(cues.client, "track.add", {{"type", "midi"}}).at("channel").at("id").get<ObjectId>();
	CHECK_THAT(reject(cues.client, "channel.set", {{"channel", midi}, {"cueSendsBypass", true}}),
		ContainsSubstring("cue sends"));

	// Q-Link (quickLink, p. 461) passes the bypass on to the other channels as they are now, like panBypass, in the
	// same undo step; a MIDI channel among them is left alone.
	const ObjectId other = run(cues.client, "track.add", {{"type", "audio"}}).at("channel").at("id").get<ObjectId>();
	run(cues.client, "channel.set",
		{{"channel", cues.track}, {"cueSendsBypass", false}, {"quickLink", Json::array({other, midi})}});
	CHECK(channelOf(cues.client, other).at("cueSendsBypass") == false);
	run(cues.client, "channel.set",
		{{"channel", cues.track}, {"cueSendsBypass", true}, {"quickLink", Json::array({other, midi})}});
	CHECK(channelOf(cues.client, cues.track).at("cueSendsBypass") == true);
	CHECK(channelOf(cues.client, other).at("cueSendsBypass") == true);
	run(cues.client, "history.undo");
	CHECK(channelOf(cues.client, cues.track).at("cueSendsBypass") == false);
	CHECK(channelOf(cues.client, other).at("cueSendsBypass") == false);
}

TEST_CASE("a cue send's level lane plays through its send", "[integration]")
{
	Cues cues(4);
	cues.addCue({"Output 3", "Output 4"});
	cues.set(cueSends({{{"cue", 1}, {"on", true}, {"level", 0.0}}}));
	const ObjectId lane = addLane(cues.client, cues.trackId, cueLevel(1));
	run(cues.client, "automationPoint.add",
		{{"lane", lane}, {"points", {{{"position", 0}, {"value", -20.0}, {"shape", "step"}}}}});
	run(cues.client, "transport.play");
	run(cues.client, "audio.render", {{"frames", 1000}});
	checkGain(cues.output(2, 1000), gain(-20.0));
	checkGain(cues.output(3, 1000), gain(-20.0));
	// The main mix keeps the channel alone.
	checkGain(cues.output(0, 1000), 1.0);
	checkGain(cues.output(1, 1000), 1.0);
	// While the lane doesn't read, the cue send's static level plays again.
	run(cues.client, "automationLane.set", {{"lane", lane}, {"read", false}});
	run(cues.client, "audio.render", {{"frames", 1000}});
	checkGain(cues.output(2, 500, 1500), 1.0, 1500);
	checkGain(cues.output(3, 500, 1500), 1.0, 1500);
}

TEST_CASE("a cue send's level set during a write pass lands in its lane", "[integration]")
{
	Engine engine;
	Client client{engine};
	run(client, "audio.setDevice", {{"blockSize", 64}});
	const Json added = run(client, "track.add", {{"type", "audio"}});
	const ObjectId channel = added.at("channel").at("id").get<ObjectId>();
	const ObjectId track = added.at("track").at("id").get<ObjectId>();
	run(client, "cue.add", {{"format", "stereo"}, {"ports", {"Cue L", "Cue R"}}});
	run(client, "channel.set", {{"channel", channel}, {"cueSends", {{{"cue", 1}, {"on", true}}}}});
	const ObjectId lane = addLane(client, track, cueLevel(1));
	run(client, "track.set", {{"track", track}, {"writeAutomation", true}});
	run(client, "audio.start");
	run(client, "transport.play");
	REQUIRE(waitPast(client, 4800));
	run(client, "channel.set", {{"channel", channel}, {"cueSends", {{{"cue", 1}, {"level", -12.0}}}}});
	const Json laneJson = laneOf(client, track, lane);
	const Json& points = laneJson.at("points");
	REQUIRE(!points.empty());
	CHECK(points.back().at("position").get<int64_t>() >= 4800);
	CHECK(points.back().at("value") == -12.0);
	run(client, "transport.stop");
	CHECK(channelOf(client, channel).at("cueSends")[0].at("level") == -12.0);
}

TEST_CASE("a cue send's level lane keeps a trim curve, which plays with its points", "[unit]")
{
	Engine engine;
	Client client{engine};
	run(client, "audio.setDevice", {{"blockSize", 64}});
	const Json added = run(client, "track.add", {{"type", "audio"}, {"timeBase", "linear"}});
	const ObjectId track = added.at("track").at("id").get<ObjectId>();
	const ObjectId channel = added.at("channel").at("id").get<ObjectId>();
	run(client, "cue.add", {{"format", "stereo"}, {"ports", {"Cue L", "Cue R"}}});
	const ObjectId lane = addLane(client, track, cueLevel(1));
	run(client, "automationPoint.add",
		{{"lane", lane}, {"points", {{{"position", 0}, {"value", -6.0}, {"shape", "step"}}}}});
	// A trim curve holds changes of at most the whole range, as a volume lane's does.
	CHECK_THAT(reject(client, "automationLane.set", {{"lane", lane}, {"trim", {{{"position", 0}, {"value", 1000.0}}}}}),
		ContainsSubstring("trim"));
	run(client, "automationLane.set", {{"lane", lane}, {"trim", {{{"position", 0}, {"value", 3.0}}}}});
	CHECK(laneOf(client, track, lane).at("trim").size() == 1);
	// It stays apart from the points, and the lane plays the two together.
	CHECK(laneOf(client, track, lane).at("points")[0].at("value") == -6.0);
	run(client, "transport.locate", {{"position", 0}});
	CHECK(playedAt(client, cueLevel(1)) == Catch::Approx(-3.0).margin(1e-9));
	// A write pass in trim mode changes the trim curve, not the points (reference manual p. 888).
	run(client, "automation.set", {{"trim", true}});
	run(client, "track.set", {{"track", track}, {"writeAutomation", true}});
	run(client, "audio.start");
	run(client, "transport.play");
	REQUIRE(waitPast(client, 4800));
	run(client, "channel.set", {{"channel", channel}, {"cueSends", {{{"cue", 1}, {"level", -3.0}}}}});
	run(client, "transport.stop");
	const Json written = laneOf(client, track, lane);
	CHECK(written.at("points")[0].at("value") == -6.0);
	CHECK(written.at("trim").size() > 1);
}

TEST_CASE("cue send level automation validates its target and is saved with the project", "[unit]")
{
	Engine engine;
	Client client(engine);
	const Json added = run(client, "track.add", {{"type", "audio"}});
	const ObjectId track = added.at("track").at("id").get<ObjectId>();
	const ObjectId channel = added.at("channel").at("id").get<ObjectId>();
	run(client, "cue.add", {{"format", "stereo"}, {"ports", {"Cue L", "Cue R"}}});
	// The cue send's level is one of the channel's parameters, in dB, up to the project's maximum volume.
	const Json listed = run(client, "parameter.list", {{"channel", channel}}).at("parameters");
	const auto parameter =
		std::find_if(listed.begin(), listed.end(), [](const Json& each) { return each.at("target") == cueLevel(1); });
	REQUIRE(parameter != listed.end());
	CHECK(parameter->at("name") == "Cue Send 1 level");
	CHECK(parameter->at("unit") == "dB");
	CHECK(parameter->at("minimum") == g_minChannelVolume);
	CHECK(parameter->at("maximum") == 6.0);
	CHECK(parameter->at("value") == 0.0);
	// parameter.set changes the level where channel.set's cueSends does.
	run(client, "parameter.set", {{"channel", channel}, {"target", cueLevel(2)}, {"value", -4.5}});
	CHECK(channelOf(client, channel).at("cueSends")[1].at("level") == -4.5);

	// A cue send is the cue mix's slot, 1 to 8, of a channel with audio; a MIDI channel and a bus have none.
	CHECK_THAT(
		reject(client, "automationLane.add", {{"track", track}, {"target", cueLevel(9)}}), ContainsSubstring("number"));
	const ObjectId midi = run(client, "track.add", {{"type", "midi"}}).at("track").at("id").get<ObjectId>();
	CHECK_THAT(reject(client, "automationLane.add", {{"track", midi}, {"target", cueLevel(1)}}),
		ContainsSubstring("cue sends"));
	const ObjectId bus = run(client, "bus.add", {{"direction", "output"}}).at("bus").at("id").get<ObjectId>();
	CHECK_THAT(reject(client, "automationLane.add", {{"bus", bus}, {"target", cueLevel(1)}}),
		ContainsSubstring("a bus has lanes of"));

	// The lane, its points and its trim curve are saved with the project.
	const ObjectId lane = addLane(client, track, cueLevel(1));
	run(client, "automationPoint.add",
		{{"lane", lane}, {"points", {{{"position", 0}, {"value", -6.0}, {"shape", "step"}}}}});
	run(client, "automationLane.set", {{"lane", lane}, {"trim", {{{"position", 0}, {"value", 3.0}}}}});
	const Project roundTrip = projectFromJson(toJson(projectFromJson(run(client, "project.get"))));
	const AutomationLane& saved = roundTrip.automation.at(lane);
	CHECK(saved.target.type == AutomationTargetType::CueSendLevel);
	CHECK(saved.target.number == 1);
	REQUIRE(saved.points.size() == 1);
	CHECK(saved.points.begin()->second.value == -6.0);
	REQUIRE(saved.trim.size() == 1);
	CHECK(saved.trim.begin()->second.value == 3.0);

	const gnubase::test::TempDir dir;
	const std::string file = (dir.path() / "cue-send-automation.dawproject").u8string();
	run(client, "project.save", {{"path", file}});
	run(client, "project.new");
	run(client, "project.load", {{"path", file}});
	const Project reloaded = projectFromJson(run(client, "project.get"));
	const auto loaded = std::find_if(reloaded.automation.begin(), reloaded.automation.end(),
		[](const auto& each) { return each.second.target.type == AutomationTargetType::CueSendLevel; });
	REQUIRE(loaded != reloaded.automation.end());
	CHECK(loaded->second.target.number == 1);
	CHECK(loaded->second.points.size() == 1);
	CHECK(loaded->second.trim.size() == 1);
}

TEST_CASE("a cue send's level lane plays at the bottom of its static level", "[integration]")
{
	Cues cues(4);
	cues.addCue({"Output 3", "Output 4"});
	// The static level's bottom is a gain of 0, which is no reason for the lane to stay out.
	cues.set(cueSends({{{"cue", 1}, {"on", true}, {"level", g_minChannelVolume}}}));
	const ObjectId lane = addLane(cues.client, cues.trackId, cueLevel(1));
	run(cues.client, "automationPoint.add",
		{{"lane", lane}, {"points", {{{"position", 0}, {"value", -6.0}, {"shape", "step"}}}}});
	run(cues.client, "transport.play");
	run(cues.client, "audio.render", {{"frames", 1000}});
	// The first block glides from the stored gain, 0, into the lane's level.
	checkGain(cues.output(2, 500, 500), gain(-6.0), 500);
	checkGain(cues.output(3, 500, 500), gain(-6.0), 500);
}

TEST_CASE("a cue send switched on while its lane reads glides into the lane's level", "[integration]")
{
	Cues cues(4);
	cues.addCue({"Output 3", "Output 4"});
	cues.set(cueSends({{{"cue", 1}, {"on", false}, {"level", 0.0}}}));
	const ObjectId lane = addLane(cues.client, cues.trackId, cueLevel(1));
	run(cues.client, "automationPoint.add",
		{{"lane", lane}, {"points", {{{"position", 0}, {"value", -6.0}, {"shape", "step"}}}}});
	run(cues.client, "transport.play");
	run(cues.client, "audio.render", {{"frames", 512}}); // eight blocks with the send off
	checkGain(cues.output(2, 512), 0.0);
	cues.set(cueSends({{{"cue", 1}, {"on", true}}}));
	run(cues.client, "audio.render", {{"frames", 1024}});
	// The block it starts to play in glides from the gain it had, 0, to the lane's over its 64 frames, as the static
	// level would, so switching the send on doesn't click.
	const double step = gain(-6.0) / 64.0;
	checkGain(
		cues.output(2, 512, 512),
		[step](size_t frame) { return frame < 64 ? step * static_cast<double>(frame + 1) : gain(-6.0); }, 512);
	checkGain(cues.output(2, 448, 1024), gain(-6.0), 1024);
	checkGain(cues.output(3, 448, 1024), gain(-6.0), 1024);
}
