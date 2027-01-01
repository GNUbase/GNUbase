// SPDX-License-Identifier: GPL-3.0-or-later
#include "engine/document/document.h"
#include "engine/document/serialize.h"
#include "engine/engine.h"
#include "testutils/testutils.h"

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <variant>
#include <vector>

using namespace gnubase::engine;
namespace test = gnubase::test;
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

	// The project's busses or channels, by value: a range-for over a member of a temporary would dangle.
	Json projectList(Client& client, const char* key)
	{
		return run(client, "project.get").at(key);
	}

	ObjectId addBus(Client& client, Json parameters)
	{
		return run(client, "bus.add", std::move(parameters)).at("bus").at("id").get<ObjectId>();
	}

	Json bus(Client& client, ObjectId id)
	{
		const Json busses = projectList(client, "busses");
		const auto entry = std::find_if(busses.begin(), busses.end(), [id](const Json& b) { return b.at("id") == id; });
		INFO("no bus " << id);
		REQUIRE(entry != busses.end());
		return *entry;
	}

	std::vector<ObjectId> busIds(Client& client, const char* direction)
	{
		std::vector<ObjectId> ids;
		for (const Json& entry : projectList(client, "busses"))
			if (entry.at("direction").get<std::string>() == direction)
				ids.push_back(entry.at("id").get<ObjectId>());
		return ids;
	}

	ObjectId mainMix(Client& client)
	{
		for (const Json& entry : projectList(client, "busses"))
			if (entry.at("mainMix") == true)
				return entry.at("id").get<ObjectId>();
		return 0;
	}

	// The project's busses as they are, without the ids that every project gives anew: a child bus says the place of
	// its parent among them.
	Json busShape(Client& client)
	{
		const Json busses = projectList(client, "busses");
		Json shape = Json::array();
		for (const Json& entry : busses)
		{
			Json copy = entry;
			copy.erase("id");
			copy["parent"] = 0;
			for (size_t i = 0; i < busses.size(); ++i)
				if (busses[i].at("id") == entry.at("parent"))
					copy["parent"] = i;
			shape.push_back(std::move(copy));
		}
		return shape;
	}

	// The dummy device with a quiet sine on every input.
	void openDevice(Client& client, int inputs, int outputs)
	{
		run(client, "audio.setDevice",
			{{"blockSize", 64}, {"inputChannels", inputs}, {"outputChannels", outputs}, {"captureSeconds", 1},
				{"input", {{"processor", "sine"}, {"parameters", {{"Frequency", 441.0}, {"Level", 0.1}}}}}});
	}

	// An audio track on the first input bus, which monitors the sine on output (a bus id).
	ObjectId addTrack(Client& client, ObjectId output, const char* format = "stereo")
	{
		const Json track = run(client, "track.add", {{"type", "audio"}, {"format", format}});
		const ObjectId channel = track.at("channel").at("id").get<ObjectId>();
		run(client, "channel.set", {{"channel", channel}, {"output", output}, {"monitor", true}});
		return channel;
	}

	std::vector<float> capture(Client& client, int channel, int frames, int64_t start = 0)
	{
		return run(client, "audio.capture", {{"channel", channel}, {"start", start}, {"frames", frames}})
			.at("samples")
			.get<std::vector<float>>();
	}

	float peak(const std::vector<float>& samples)
	{
		float result = 0.0f;
		for (const float sample : samples)
			result = std::max(result, std::abs(sample));
		return result;
	}

	// The peak of each device output in the next frames rendered.
	std::vector<float> outputPeaks(Client& client, int outputs, int frames = 1000)
	{
		const auto start = run(client, "audio.get").at("capturedFrames").get<int64_t>();
		run(client, "audio.render", {{"frames", frames}});
		std::vector<float> peaks;
		peaks.reserve(static_cast<size_t>(outputs));
		for (int channel = 0; channel < outputs; ++channel)
			peaks.push_back(peak(capture(client, channel, frames, start)));
		return peaks;
	}

	constexpr float g_sinePeak = 0.1f;

	bool sounds(float level, float times = 1.0f)
	{
		return std::abs(level - (g_sinePeak * times)) < 0.002f;
	}

	Json names(std::initializer_list<const char*> ports)
	{
		Json result = Json::array();
		for (const char* port : ports)
			result.push_back(port);
		return result;
	}
}

TEST_CASE("output bus direct routes switch hardware mappings and preserve the main mapping", "[unit]")
{
	Engine engine;
	Client client(engine);
	const ObjectId out = mainMix(client);
	const Json alternate = {{"slot", 2}, {"format", "stereo"}, {"ports", names({"Output 3", "Output 4"})}};
	const auto change = [&](Json routing)
	{ return run(client, "bus.set", {{"bus", out}, {"directRouting", std::move(routing)}}).at("bus"); };
	Json configured = change({{"routes", {alternate}}});
	CHECK(configured.at("directRouting").at("routes").size() == 8);
	CHECK(configured.at("directRouting").at("routes")[0].at("active") == true);
	configured = change({{"routes", {{{"slot", 2}, {"active", true}}}}});
	CHECK(configured.at("directRouting").at("routes")[0].at("active") == false);
	CHECK(configured.at("directRouting").at("routes")[1].at("active") == true);
	CHECK(configured.at("ports") == Json::array());
	configured = change({{"summing", true}, {"routes", {{{"slot", 1}, {"active", true}}}}});
	CHECK(configured.at("directRouting").at("routes")[1].at("active") == true);
	configured = change({{"routes", {{{"slot", 1}, {"ports", names({"Output 5", "Output 6"})}}}}});
	CHECK(configured.at("ports") == names({"Output 5", "Output 6"}));
	run(client, "bus.set", {{"bus", out}, {"ports", names({"Output 1", "Output 2"})}});
	CHECK(bus(client, out).at("directRouting").at("routes")[0].at("ports") == names({"Output 1", "Output 2"}));
	const Json before = bus(client, out);
	CHECK_THAT(
		reject(client, "bus.set", {{"bus", out}, {"directRouting", {{"routes", {{{"slot", 3}, {"active", true}}}}}}}),
		ContainsSubstring("mapping"));
	CHECK(bus(client, out) == before);
	CHECK_THAT(reject(client, "bus.set", {{"bus", busIds(client, "input")[0]}, {"directRouting", {{"summing", true}}}}),
		ContainsSubstring("top-level output"));
	CHECK_THAT(reject(client, "bus.set",
				   {{"bus", out}, {"directRouting", {{"routes", {{{"slot", 2}, {"ports", names({"A"})}}}}}}}),
		ContainsSubstring("ports"));
	const test::TempDir dir;
	const std::string file = (dir.path() / "routes.dawproject").string();
	run(client, "project.save", {{"path", file}});
	run(client, "project.new");
	run(client, "project.load", {{"path", file}});
	CHECK(bus(client, out) == before);
	change({{"summing", false}});
	run(client, "history.undo");
	CHECK(bus(client, out) == before);
	change({{"summing", false}});
	CHECK(bus(client, out).at("directRouting").at("routes")[0].at("active") == true);
	CHECK(bus(client, out).at("directRouting").at("routes")[1].at("active") == false);
	change({{"routes", {{{"slot", 2}, {"active", true}}}}});
	change({{"routes", {{{"slot", 2}, {"ports", Json::array()}}}}});
	CHECK(bus(client, out).at("directRouting").at("routes")[0].at("active") == true);
	const ObjectId surround = addBus(client, {{"direction", "output"}, {"format", "5.1"}});
	const ObjectId child = addBus(client, {{"parent", surround}, {"format", "stereo"}});
	CHECK_THAT(reject(client, "bus.set", {{"bus", child}, {"directRouting", {{"summing", true}}}}),
		ContainsSubstring("top-level output"));
}

TEST_CASE("output bus direct routes survive presets and remap missing ports in every slot", "[integration]")
{
	Engine engine;
	Client client(engine);
	openDevice(client, 2, 6);
	const ObjectId out = mainMix(client);
	run(client, "bus.set",
		{{"bus", out},
			{"directRouting",
				{{"routes", {{{"slot", 8}, {"ports", names({"Missing", "Output 6"})}, {"active", true}}}}}}});
	const Json expected = bus(client, out).at("directRouting");
	run(client, "bus.savePreset", {{"direction", "output"}, {"name", "Hardware routes"}});
	run(client, "bus.applyPreset", {{"direction", "output"}, {"name", "Hardware routes"}});
	const ObjectId applied = mainMix(client);
	CHECK(bus(client, applied).at("directRouting") == expected);
	CHECK(run(client, "audio.ports").at("missing")[0].at("name") == "Missing");
	CHECK(run(client, "audio.ports").at("outputs")[5].at("busses") == Json::array({applied}));
	run(client, "bus.remapPorts", {{"direction", "output"}, {"ports", {{"Missing", "Output 5"}}}});
	CHECK(run(client, "audio.ports").at("missing").empty());
	CHECK(bus(client, applied).at("directRouting").at("routes")[7].at("ports") == names({"Output 5", "Output 6"}));
	run(client, "history.undo");
	CHECK(bus(client, applied).at("directRouting") == expected);
	run(client, "project.new");
	CHECK(bus(client, mainMix(client)).at("directRouting") == expected);
}

TEST_CASE("output bus direct routes play post fader to switched or summed hardware outputs", "[integration]")
{
	Engine engine;
	Client client(engine);
	openDevice(client, 2, 6);
	const ObjectId out = mainMix(client);
	addTrack(client, out);
	run(client, "bus.set",
		{{"bus", out}, {"volume", -6.020599913279624},
			{"directRouting",
				{{"routes", {{{"slot", 2}, {"format", "mono"}, {"ports", names({"Output 3"})}, {"active", true}}}}}}});
	std::vector<float> peaks = outputPeaks(client, 6);
	CHECK(peaks[0] == 0.0f);
	CHECK(peaks[1] == 0.0f);
	CHECK(sounds(peaks[2], static_cast<float>(std::sqrt(0.5))));
	run(client, "bus.set",
		{{"bus", out}, {"directRouting", {{"summing", true}, {"routes", {{{"slot", 1}, {"active", true}}}}}}});
	peaks = outputPeaks(client, 6);
	CHECK(sounds(peaks[0], 0.5f));
	CHECK(sounds(peaks[1], 0.5f));
	CHECK(sounds(peaks[2], static_cast<float>(std::sqrt(0.5))));
	run(client, "bus.set", {{"bus", out}, {"directRouting", {{"routes", {{{"slot", 2}, {"ports", Json::array()}}}}}}});
	CHECK(outputPeaks(client, 6)[2] == 0.0f);
}

TEST_CASE("the main mix's hardware routes carry Listen audition and the test signal with metering", "[integration]")
{
	const std::string source = GENERATE("listen", "audition", "test signal", "mix");
	const std::string format = GENERATE("mono", "stereo", "5.1");
	const bool summing = GENERATE(false, true);
	CAPTURE(source, format, summing);
	Engine engine;
	Client client(engine);
	openDevice(client, 2, 8);
	const ObjectId out = mainMix(client);
	int width = 2;
	if (format == "mono")
		width = 1;
	else if (format == "5.1")
		width = 6;
	Json ports = Json::array();
	for (int c = 0; c < width; ++c)
		ports.push_back("Output " + std::to_string(c + 3));
	run(client, "bus.set",
		{{"bus", out},
			{"directRouting", {{"routes", {{{"slot", 2}, {"format", format}, {"ports", ports}, {"active", true}}}}}}});
	if (summing)
		run(client, "bus.set",
			{{"bus", out}, {"directRouting", {{"summing", true}, {"routes", {{{"slot", 1}, {"active", true}}}}}}});
	const test::TempDir dir;
	if (source == "listen")
	{
		// Only Listen reaches the main mix: the track's ordinary output is disconnected.
		const ObjectId channel = addTrack(client, 0);
		run(client, "channel.set", {{"channel", channel}, {"listen", true}});
	}
	else if (source == "audition")
	{
		test::Audio audio;
		audio.channels = 2;
		audio.samples.assign(19200, g_sinePeak);
		const std::string file = (dir.path() / "audition.wav").u8string();
		test::writeWav(file, audio);
		const Json media = run(client, "media.add", {{"path", file}}).at("media").at("id");
		run(client, "audition.start", {{"media", media}, {"position", 0}});
	}
	else if (source == "test signal")
	{
		run(client, "audio.testSignal", {{"enabled", true}});
	}
	else
	{
		addTrack(client, out);
	}
	run(client, "audio.render", {{"frames", 256}}); // finish the Listen and monitoring glides
	run(client, "meter.reset");
	const std::vector<float> peaks = outputPeaks(client, 8, 4800); // fill the meter's measurement window
	CHECK(sounds(peaks[0], summing ? 1.0f : 0.0f));
	CHECK(sounds(peaks[1], summing ? 1.0f : 0.0f));
	CHECK(sounds(peaks[2], format == "mono" ? static_cast<float>(std::sqrt(2.0)) : 1.0f));
	CHECK(sounds(peaks[3], format == "mono" ? 0.0f : 1.0f));
	for (size_t c = 4; c < peaks.size(); ++c)
		CHECK(peaks[c] == 0.0f);
	const Json main = run(client, "meter.get").at("main");
	REQUIRE(!main.at("peak").empty());
	REQUIRE(main.at("peak")[0].is_number());
	CHECK(main.at("peak")[0].get<double>() > -21.0);
	CHECK(main.at("peak")[0].get<double>() < -16.0);
	REQUIRE(main.at("truePeak")[0].is_number());
	CHECK(main.at("truePeak")[0].get<double>() > -21.0);
}

TEST_CASE("busses use device ports by name, one per channel", "[unit]")
{
	Engine engine;
	Client client(engine);
	const ObjectId out =
		addBus(client, {{"direction", "output"}, {"format", "stereo"}, {"ports", names({"Output 3", "Output 4"})}});
	CHECK(bus(client, out).at("ports") == names({"Output 3", "Output 4"}));
	CHECK(bus(client, busIds(client, "output")[0]).at("ports") == Json::array()); // the new project's: automatic

	run(client, "bus.set", {{"bus", out}, {"ports", names({"Output 1", ""})}});
	CHECK(bus(client, out).at("ports") == names({"Output 1", ""}));
	run(client, "history.undo");
	CHECK(bus(client, out).at("ports") == names({"Output 3", "Output 4"}));
	run(client, "bus.set", {{"bus", out}, {"ports", Json::array()}});
	CHECK(bus(client, out).at("ports") == Json::array());

	CHECK_THAT(reject(client, "bus.set", {{"bus", out}, {"ports", names({"Output 1"})}}), ContainsSubstring("2 ports"));
	CHECK_THAT(reject(client, "bus.add", {{"direction", "input"}, {"format", "mono"}, {"ports", names({"A", "B"})}}),
		ContainsSubstring("1 port"));
}

TEST_CASE("a bus without a name is named after its format and direction", "[unit]")
{
	Engine engine;
	Client client(engine);
	CHECK(bus(client, addBus(client, {{"direction", "input"}})).at("name") == "Stereo In 2");
	CHECK(bus(client, addBus(client, {{"direction", "output"}, {"format", "5.1"}})).at("name") == "5.1 Out");
	CHECK(bus(client, addBus(client, {{"direction", "output"}, {"channels", 1}})).at("name") == "Mono Out");
	CHECK(bus(client, addBus(client, {{"direction", "output"}, {"channels", 1}})).at("name") == "Mono Out 2");
	CHECK_THAT(reject(client, "bus.add", {{"format", "stereo"}}), ContainsSubstring("direction"));
}

TEST_CASE("the main mix is the default output and moves on when it is removed", "[unit]")
{
	Engine engine;
	Client client(engine);
	const ObjectId stereoOut = busIds(client, "output")[0];
	CHECK(mainMix(client) == stereoOut);
	const ObjectId other = addBus(client, {{"direction", "output"}, {"name", "Other"}});
	CHECK(bus(client, other).at("mainMix") == false);

	run(client, "bus.set", {{"bus", other}, {"mainMix", true}});
	CHECK(mainMix(client) == other);
	CHECK(bus(client, stereoOut).at("mainMix") == false);
	const Json track = run(client, "track.add", {{"type", "audio"}});
	CHECK(track.at("channel").at("output") == other);

	run(client, "bus.remove", {{"bus", other}});
	CHECK(mainMix(client) == stereoOut);
	run(client, "history.undo");
	CHECK(mainMix(client) == other);

	CHECK_THAT(reject(client, "bus.set", {{"bus", other}, {"mainMix", false}}), ContainsSubstring("main mix"));
	CHECK_THAT(reject(client, "bus.set", {{"bus", busIds(client, "input")[0]}, {"mainMix", true}}),
		ContainsSubstring("output"));

	// The first output bus of a project without any becomes its main mix.
	run(client, "bus.remove", {{"bus", stereoOut}});
	run(client, "bus.remove", {{"bus", other}});
	CHECK(mainMix(client) == 0);
	const ObjectId first = addBus(client, {{"direction", "output"}});
	CHECK(mainMix(client) == first);
}

TEST_CASE("child busses take channels of their parent", "[unit]")
{
	Engine engine;
	Client client(engine);
	const ObjectId surround = addBus(client, {{"direction", "output"}, {"name", "Surround"}, {"format", "5.1"}});
	const ObjectId front = addBus(client, {{"parent", surround}, {"format", "stereo"}});
	const Json frontBus = bus(client, front);
	CHECK(frontBus.at("direction") == "output");
	CHECK(frontBus.at("parent") == surround);
	CHECK(frontBus.at("parentChannels") == Json::array({0, 1}));
	CHECK(frontBus.at("name") == "Stereo (L R)");
	const ObjectId rear = addBus(client, {{"parent", surround}, {"format", "stereo"}, {"parentChannels", {4, 5}}});
	CHECK(bus(client, rear).at("name") == "Stereo (Ls Rs)");
	CHECK(bus(client, addBus(client, {{"parent", surround}, {"format", "LRC"}})).at("parentChannels") ==
		Json::array({0, 1, 2}));

	CHECK_THAT(reject(client, "bus.add", {{"parent", front}, {"channels", 1}}), ContainsSubstring("child"));
	CHECK_THAT(reject(client, "bus.add", {{"parent", surround}, {"format", "5.1"}}), ContainsSubstring("fewer"));
	CHECK_THAT(reject(client, "bus.add", {{"parent", surround}, {"format", "stereo"}, {"parentChannels", {4, 6}}}),
		ContainsSubstring("parentChannels"));
	CHECK_THAT(reject(client, "bus.add", {{"parent", surround}, {"format", "stereo"}, {"parentChannels", {4, 4}}}),
		ContainsSubstring("parentChannels"));
	CHECK_THAT(reject(client, "bus.add", {{"parent", surround}, {"format", "stereo"}, {"parentChannels", {4}}}),
		ContainsSubstring("parentChannels"));
	// Channels beyond int don't wrap around to valid ones (4294967300 would be 4).
	CHECK_THAT(reject(client, "bus.add",
				   {{"parent", surround}, {"format", "stereo"},
					   {"parentChannels", {int64_t{4294967300}, int64_t{4294967301}}}}),
		ContainsSubstring("parentChannels"));
	CHECK_THAT(
		reject(client, "bus.add", {{"direction", "output"}, {"parentChannels", {0, 1}}}), ContainsSubstring("child"));
	CHECK_THAT(
		reject(client, "bus.add", {{"parent", surround}, {"direction", "input"}}), ContainsSubstring("direction"));
	CHECK_THAT(reject(client, "bus.add", {{"parent", surround}, {"format", "LRS"}}), ContainsSubstring("speakers"));
	CHECK_THAT(reject(client, "bus.set", {{"bus", rear}, {"ports", names({"Output 1", "Output 2"})}}),
		ContainsSubstring("parent"));
	CHECK_THAT(reject(client, "bus.set", {{"bus", rear}, {"mainMix", true}}), ContainsSubstring("child"));

	// A track routed to a child bus; the graph adds the child to its parent.
	const ObjectId channel = addTrack(client, rear);
	const Json graph = run(client, "graph.get");
	const auto index = [&graph](ObjectId object)
	{
		const Json& nodes = graph.at("nodes");
		for (size_t i = 0; i < nodes.size(); ++i)
			if (nodes[i].at("object") == object)
				return static_cast<int>(i);
		return -1;
	};
	CHECK(graph.at("nodes")[static_cast<size_t>(index(surround))].at("audioInputs") ==
		Json::array({index(front), index(rear), index(front) + 2}));
	CHECK(graph.at("nodes")[static_cast<size_t>(index(rear))].at("audioInputs") == Json::array({index(channel)}));

	// Removing the parent removes its children and disconnects what used them.
	run(client, "bus.remove", {{"bus", surround}});
	CHECK(busIds(client, "output").size() == 1);
	for (const Json& entry : projectList(client, "channels"))
		if (entry.at("id") == channel)
			CHECK(entry.at("output") == 0);
}

TEST_CASE("several busses are renamed with incrementing numbers or letters", "[unit]")
{
	Engine engine;
	Client client(engine);
	std::vector<ObjectId> ids = busIds(client, "output");
	for (int i = 0; i < 3; ++i)
		ids.push_back(addBus(client, {{"direction", "output"}}));
	const auto nameOf = [&client](ObjectId id) { return bus(client, id).at("name").get<std::string>(); };

	// From the bus whose name was edited to the bottom, then from the top.
	run(client, "bus.rename", {{"busses", {ids[2], ids[0], ids[3]}}, {"name", "Out 09"}});
	CHECK(nameOf(ids[2]) == "Out 09");
	CHECK(nameOf(ids[3]) == "Out 10");
	CHECK(nameOf(ids[0]) == "Out 11");
	CHECK(nameOf(ids[1]) == "Stereo Out 2");

	run(client, "bus.rename", {{"busses", {ids[1], ids[2]}}, {"name", "Bus Y"}});
	CHECK(nameOf(ids[1]) == "Bus Y");
	CHECK(nameOf(ids[2]) == "Bus Z");
	run(client, "history.undo");
	CHECK(nameOf(ids[1]) == "Stereo Out 2");

	CHECK_THAT(reject(client, "bus.rename", {{"busses", {ids[0], ids[1], ids[2]}}, {"name", "Bus Y"}}),
		ContainsSubstring("Z"));
	CHECK_THAT(
		reject(client, "bus.rename", {{"busses", {ids[0], ids[1]}}, {"name", "Bus"}}), ContainsSubstring("number"));
	CHECK_THAT(reject(client, "bus.rename", {{"busses", {ids[0], 999}}, {"name", "Bus 1"}}), ContainsSubstring("999"));
}

TEST_CASE("output busses play on their ports, and busses that share a port add up there", "[integration]")
{
	Engine engine;
	Client client(engine);
	openDevice(client, 2, 8);
	const ObjectId stereoOut = busIds(client, "output")[0];
	const ObjectId rear = addBus(client, {{"direction", "output"}, {"ports", names({"Output 3", "Output 4"})}});
	addTrack(client, stereoOut);
	addTrack(client, rear);
	std::vector<float> peaks = outputPeaks(client, 8);
	CHECK(sounds(peaks[0]));
	CHECK(sounds(peaks[1]));
	CHECK(sounds(peaks[2]));
	CHECK(sounds(peaks[3]));
	CHECK(peaks[4] == 0.0f);

	// The same port for both: they add up, and Output 3 falls silent.
	run(client, "bus.set", {{"bus", rear}, {"ports", names({"Output 1", "Output 6"})}});
	peaks = outputPeaks(client, 8);
	CHECK(sounds(peaks[0], 2.0f));
	CHECK(sounds(peaks[1]));
	CHECK(peaks[2] == 0.0f);
	CHECK(sounds(peaks[5]));

	// A child bus plays on its parent's ports, where its channels are.
	const ObjectId surround = addBus(client,
		{{"direction", "output"}, {"format", "5.1"},
			{"ports", names({"Output 3", "Output 4", "Output 5", "Output 6", "Output 7", "Output 8"})}});
	run(client, "bus.set", {{"bus", rear}, {"ports", names({"", ""})}});
	const ObjectId back = addBus(client, {{"parent", surround}, {"format", "stereo"}, {"parentChannels", {4, 5}}});
	addTrack(client, back);
	peaks = outputPeaks(client, 8);
	CHECK(sounds(peaks[0]));
	CHECK(peaks[2] == 0.0f);
	CHECK(peaks[5] == 0.0f);
	CHECK(sounds(peaks[6]));
	CHECK(sounds(peaks[7]));
}

TEST_CASE("a bus's fader scales what goes through it, as an undo step saved with the project", "[integration]")
{
	const test::TempDir dir;
	const std::string file = (dir.path() / "bus-fader.dawproject").u8string();
	Engine engine;
	Client client(engine);
	openDevice(client, 2, 8);
	const ObjectId stereoOut = busIds(client, "output")[0];
	const ObjectId stereoIn = busIds(client, "input")[0];
	addTrack(client, stereoOut); // monitors the sine of the first input bus on the output
	const auto gain = [](double decibels) { return std::pow(10.0, decibels / 20.0); };
	CHECK(sounds(outputPeaks(client, 8)[0]));

	// The output bus's fader (reference manual p. 440) scales what goes to the device.
	run(client, "bus.set", {{"bus", stereoOut}, {"volume", -6.0}});
	CHECK(bus(client, stereoOut).at("volume") == -6.0);
	CHECK(sounds(outputPeaks(client, 8)[0], static_cast<float>(gain(-6.0))));

	// The input bus's fader scales what the tracks get from the device.
	run(client, "history.undo");
	run(client, "bus.set", {{"bus", stereoIn}, {"volume", -6.0}});
	CHECK(sounds(outputPeaks(client, 8)[0], static_cast<float>(gain(-6.0))));

	// One undo step takes the fader back.
	run(client, "history.undo");
	CHECK(bus(client, stereoIn).at("volume") == 0.0);
	CHECK(sounds(outputPeaks(client, 8)[0]));

	// The fader is clamped from -144 dB to the project's maximum volume.
	run(client, "bus.set", {{"bus", stereoOut}, {"volume", 100.0}});
	CHECK(bus(client, stereoOut).at("volume") == 6.0);
	run(client, "bus.set", {{"bus", stereoOut}, {"volume", -200.0}});
	CHECK(bus(client, stereoOut).at("volume") == -144.0);

	// The fader is saved with the project.
	run(client, "bus.set", {{"bus", stereoOut}, {"volume", -3.0}});
	const Json before = run(client, "project.get").at("busses");
	run(client, "project.save", {{"path", file}});
	run(client, "project.new");
	run(client, "project.load", {{"path", file}});
	CHECK(run(client, "project.get").at("busses") == before);
}

TEST_CASE(
	"a bus step that changes only the fader names a bus.volume.changed, so that views need no read for it", "[unit]")
{
	Engine engine;
	Client client(engine);
	openDevice(client, 2, 8);
	const ObjectId stereoOut = busIds(client, "output")[0];
	while (client.poll())
	{
	} // what came before goes

	// Only the volume — the fader (reference manual p. 440) — changed: a bus.volume.changed, which the views that
	// show no bus name or ports take as a step that needs no project read, as a channel's levels do (#1881).
	run(client, "bus.set", {{"bus", stereoOut}, {"volume", -6.0}});
	std::vector<std::string> names;
	std::vector<std::string> step;
	while (const auto message = client.poll())
		if (const auto* event = std::get_if<Event>(&*message))
		{
			names.push_back(event->name);
			if (event->name == "history.changed")
				for (const Json& name : event->data.at("events"))
					step.push_back(name.get<std::string>());
		}
	CHECK(names == std::vector<std::string>{"bus.volume.changed", "history.changed", "project.titleChanged"});
	CHECK(step == std::vector<std::string>{"bus.volume.changed"});

	// Anything else about the bus — its name or its ports — stays a bus.changed, which they read for.
	while (client.poll())
	{
	}
	run(client, "bus.set", {{"bus", stereoOut}, {"name", "Main"}});
	names.clear();
	step.clear();
	while (const auto message = client.poll())
		if (const auto* event = std::get_if<Event>(&*message))
		{
			names.push_back(event->name);
			if (event->name == "history.changed")
				for (const Json& name : event->data.at("events"))
					step.push_back(name.get<std::string>());
		}
	CHECK(names == std::vector<std::string>{"bus.changed", "history.changed"});
	CHECK(step == std::vector<std::string>{"bus.changed"});
}

TEST_CASE("input busses take their ports, input child busses their parent's channels", "[integration]")
{
	Engine engine;
	Client client(engine);
	openDevice(client, 4, 2);
	const ObjectId stereoIn = busIds(client, "input")[0];
	const ObjectId channel = addTrack(client, busIds(client, "output")[0]);
	CHECK(sounds(outputPeaks(client, 2)[0]));

	// A port the device doesn't have is silent; one it has plays.
	run(client, "bus.set", {{"bus", stereoIn}, {"ports", names({"Input 9", "Input 10"})}});
	CHECK(outputPeaks(client, 2)[0] == 0.0f);
	run(client, "bus.set", {{"bus", stereoIn}, {"ports", names({"Input 4", ""})}});
	std::vector<float> peaks = outputPeaks(client, 2);
	CHECK(sounds(peaks[0]));
	CHECK(peaks[1] == 0.0f);

	const ObjectId quadro = addBus(
		client, {{"direction", "input"}, {"format", "quadro"}, {"ports", names({"", "", "Input 1", "Input 2"})}});
	const ObjectId rear = addBus(client, {{"parent", quadro}, {"format", "stereo"}, {"parentChannels", {2, 3}}});
	run(client, "channel.set", {{"channel", channel}, {"input", rear}});
	peaks = outputPeaks(client, 2);
	CHECK(sounds(peaks[0]));
	CHECK(sounds(peaks[1]));
}

TEST_CASE("audio.ports lists the device's ports with their busses, the main mix and missing ports", "[integration]")
{
	Engine engine;
	Client client(engine);
	openDevice(client, 2, 4);
	const ObjectId stereoIn = busIds(client, "input")[0];
	const ObjectId stereoOut = busIds(client, "output")[0];
	const ObjectId cue = addBus(client, {{"direction", "output"}, {"ports", names({"Output 1", "Output 9"})}});
	const ObjectId front = addBus(client, {{"parent", cue}, {"format", "mono"}, {"parentChannels", {1}}});
	// Without ports of its own, a bus takes the ports after those of the busses before it: here beyond the device's.
	const ObjectId spare = addBus(client, {{"direction", "output"}, {"name", "Spare"}});

	const Json ports = run(client, "audio.ports");
	REQUIRE(ports.at("inputs").size() == 2);
	CHECK(ports.at("inputs")[0] ==
		Json{{"name", "Input 1"}, {"showAs", "Input 1"}, {"visible", true}, {"busses", {stereoIn}},
			{"cueMixes", Json::array()}, {"controlRoom", Json::array()}});
	REQUIRE(ports.at("outputs").size() == 4);
	CHECK(ports.at("outputs")[0] ==
		Json{{"name", "Output 1"}, {"showAs", "Output 1"}, {"visible", true}, {"busses", {stereoOut, cue}},
			{"cueMixes", Json::array()}, {"controlRoom", Json::array()}});
	CHECK(ports.at("outputs")[2] ==
		Json{{"name", "Output 3"}, {"showAs", "Output 3"}, {"visible", true}, {"busses", Json::array()},
			{"cueMixes", Json::array()}, {"controlRoom", Json::array()}});
	CHECK(ports.at("busses") ==
		Json::array({{{"bus", stereoIn}, {"ports", names({"Input 1", "Input 2"})}},
			{{"bus", stereoOut}, {"ports", names({"Output 1", "Output 2"})}},
			{{"bus", cue}, {"ports", {"Output 1", nullptr}}}, {{"bus", front}, {"ports", {nullptr}}},
			{{"bus", spare}, {"ports", {nullptr, nullptr}}}}));
	CHECK(ports.at("missing") ==
		Json::array({{{"name", "Output 9"}, {"direction", "output"}, {"busses", {cue}}, {"cueMixes", Json::array()}}}));
	CHECK(ports.at("beyondDevice") ==
		Json::array({{{"bus", spare}, {"direction", "output"}, {"channels", Json::array({0, 1})}}}));
	CHECK(ports.at("mainMix") == stereoOut);
	run(client, "bus.set", {{"bus", spare}, {"ports", names({"Output 3", "Output 4"})}});
	CHECK(run(client, "audio.ports").at("beyondDevice") == Json::array());
	run(client, "bus.set", {{"bus", spare}, {"mainMix", true}});
	CHECK(run(client, "audio.ports").at("mainMix") == spare);
	// Without output busses there is no main mix.
	for (const ObjectId bus : {stereoOut, cue, spare})
		run(client, "bus.remove", {{"bus", bus}});
	CHECK(run(client, "audio.ports").at("mainMix").is_null());
}

TEST_CASE("a project opened on a device with fewer ports finds its missing ports and remaps them", "[integration]")
{
	const test::TempDir dir;
	const std::string file = (dir.path() / "ports.dawproject").u8string();
	Engine engine;
	Client client(engine);
	openDevice(client, 2, 8);
	const ObjectId main = busIds(client, "output")[0];
	run(client, "bus.set", {{"bus", main}, {"ports", names({"Output 1", "Output 2"})}});
	const ObjectId b =
		addBus(client, {{"direction", "output"}, {"name", "B"}, {"ports", names({"Output 3", "Output 4"})}});
	const ObjectId c =
		addBus(client, {{"direction", "output"}, {"name", "C"}, {"ports", names({"Output 5", "Output 6"})}});
	for (const ObjectId output : {main, b, c})
		addTrack(client, output);
	std::vector<float> peaks = outputPeaks(client, 8);
	CHECK(sounds(peaks[5]));
	run(client, "project.save", {{"path", file}});

	// On two outputs, B and C have no ports: they are listed and silent, and the project keeps their names.
	run(client, "project.new");
	openDevice(client, 2, 2);
	run(client, "project.load", {{"path", file}});
	const Json ports = run(client, "audio.ports");
	CHECK(ports.at("missing") ==
		Json::array({{{"name", "Output 3"}, {"direction", "output"}, {"busses", {b}}, {"cueMixes", Json::array()}},
			{{"name", "Output 4"}, {"direction", "output"}, {"busses", {b}}, {"cueMixes", Json::array()}},
			{{"name", "Output 5"}, {"direction", "output"}, {"busses", {c}}, {"cueMixes", Json::array()}},
			{{"name", "Output 6"}, {"direction", "output"}, {"busses", {c}}, {"cueMixes", Json::array()}}}));
	CHECK(bus(client, b).at("ports") == names({"Output 3", "Output 4"}));
	peaks = outputPeaks(client, 2);
	CHECK(sounds(peaks[0]));
	CHECK(sounds(peaks[1]));

	// Re-routed to the two outputs there are, all three busses play on them.
	run(client, "bus.remapPorts",
		{{"direction", "output"},
			{"ports",
				{{"Output 3", "Output 1"}, {"Output 4", "Output 2"}, {"Output 5", "Output 1"},
					{"Output 6", "Output 2"}}}});
	CHECK(run(client, "audio.ports").at("missing") == Json::array());
	CHECK(bus(client, c).at("ports") == names({"Output 1", "Output 2"}));
	openDevice(client, 2, 2); // from the start
	run(client, "audio.render", {{"frames", 4800}});
	test::Audio audio;
	audio.channels = 2;
	const std::vector<float> left = capture(client, 0, 4800);
	const std::vector<float> right = capture(client, 1, 4800);
	for (size_t i = 0; i < left.size(); ++i)
	{
		audio.samples.push_back(left[i]);
		audio.samples.push_back(right[i]);
	}
	CHECK(sounds(peak(left), 3.0f));
	const test::AudioDiff diff =
		test::compareWithGolden("bus-ports-remapped", audio, 1e-5f); // sin() differs by platform
	INFO(diff.report);
	CHECK(diff.equal);
	run(client, "history.undo");
	CHECK(run(client, "audio.ports").at("missing").size() == 4);

	// Back on the device it was made on, the project finds every port again.
	openDevice(client, 2, 8);
	CHECK(run(client, "audio.ports").at("missing") == Json::array());
	CHECK(sounds(outputPeaks(client, 8)[5]));

	CHECK_THAT(reject(client, "bus.remapPorts", {{"direction", "output"}, {"ports", {{"Output 3", 7}}}}),
		ContainsSubstring("string"));
}

TEST_CASE("busses, ports, child busses and the main mix are saved with the project", "[integration]")
{
	const test::TempDir dir;
	const std::string file = (dir.path() / "busses.dawproject").u8string();
	Engine engine;
	Client client(engine);
	const ObjectId surround = addBus(client,
		{{"direction", "output"}, {"name", "Surround"}, {"format", "5.1"},
			{"ports", names({"A", "B", "C", "D", "E", "F"})}});
	const ObjectId rear = addBus(client, {{"parent", surround}, {"format", "stereo"}, {"parentChannels", {4, 5}}});
	run(client, "bus.set", {{"bus", surround}, {"mainMix", true}});
	addTrack(client, rear);
	const Json before = run(client, "project.get").at("busses");
	run(client, "project.save", {{"path", file}});
	run(client, "project.new");
	run(client, "project.load", {{"path", file}});
	CHECK(run(client, "project.get").at("busses") == before);
	Json wrapped = run(client, "project.get");
	for (Json& entry : wrapped.at("busses"))
		if (entry.at("id") == rear)
			entry["parentChannels"] = {int64_t{4294967300}, int64_t{4294967301}};
	CHECK_THROWS_AS(projectFromJson(wrapped), std::invalid_argument);

	// project.xml: the main mix is the first master channel, and the child's track goes to its parent.
	const std::string xml = test::readZip(file).at("project.xml");
	const auto firstMaster = xml.find("role=\"master\"");
	REQUIRE(firstMaster != std::string::npos);
	CHECK(xml.rfind("name=\"Surround\"", firstMaster) != std::string::npos);
	CHECK(xml.rfind("name=\"Stereo Out\"", firstMaster) == std::string::npos);
	CHECK(xml.find("id=\"o" + std::to_string(rear) + "\"") == std::string::npos);
	CHECK(xml.find("destination=\"o" + std::to_string(surround) + "\"") != std::string::npos);
}

TEST_CASE("bus presets: standard, from the device's ports, and the user's own", "[integration]")
{
	Engine engine;
	Client client(engine);
	openDevice(client, 4, 2);
	const auto presets = [&client](const char* direction)
	{ return run(client, "bus.presets", {{"direction", direction}}).at("presets"); };
	const auto preset = [](const Json& list, const std::string& name)
	{
		const auto entry =
			std::find_if(list.begin(), list.end(), [&name](const Json& p) { return p.at("name") == name; });
		INFO("no preset " << name);
		REQUIRE(entry != list.end());
		return *entry;
	};

	const Json inputs = presets("input");
	CHECK(preset(inputs, "Stereo").at("kind") == "standard");
	CHECK(preset(inputs, "5.1").at("busses")[0].at("format") == "5.1");
	const Json monos = preset(inputs, "4 Mono Ins");
	CHECK(monos.at("kind") == "hardware");
	REQUIRE(monos.at("busses").size() == 4);
	CHECK(monos.at("busses")[3] ==
		Json{{"name", "Mono In 4"}, {"format", "mono"}, {"ports", names({"Input 4"})}, {"children", Json::array()}});
	CHECK(preset(inputs, "2 Stereo Ins").at("busses")[1].at("ports") == names({"Input 3", "Input 4"}));
	CHECK(preset(presets("output"), "1 Stereo Out").at("busses").size() == 1);

	// Applying a preset replaces the busses; channels move to the bus at the same place.
	const ObjectId channel = addTrack(client, busIds(client, "output")[0]);
	run(client, "bus.applyPreset", {{"direction", "input"}, {"name", "2 Stereo Ins"}});
	const std::vector<ObjectId> applied = busIds(client, "input");
	REQUIRE(applied.size() == 2);
	CHECK(bus(client, applied[1]).at("name") == "Stereo In 2");
	const auto inputOf = [&client, channel]
	{
		for (const Json& entry : projectList(client, "channels"))
			if (entry.at("id") == channel)
				return entry.at("input").get<ObjectId>();
		return ObjectId{0};
	};
	CHECK(inputOf() == applied[0]);
	CHECK(sounds(outputPeaks(client, 2)[0]));

	// The user's own presets, and Default for new projects.
	const ObjectId extra = addBus(client, {{"direction", "input"}, {"name", "Extra"}, {"format", "quadro"}});
	addBus(client, {{"parent", extra}, {"format", "stereo"}, {"parentChannels", {2, 3}}});
	run(client, "bus.savePreset", {{"direction", "input"}, {"name", "Default"}});
	const Json mine = preset(presets("input"), "Default");
	CHECK(mine.at("kind") == "user");
	REQUIRE(mine.at("busses").size() == 3);
	CHECK(mine.at("busses")[2].at("children")[0] ==
		Json{{"name", "Stereo (Ls Rs)"}, {"format", "stereo"}, {"parentChannels", {2, 3}}, {"volume", 0.0}});
	run(client, "project.new");
	const Json busses = run(client, "project.get").at("busses");
	REQUIRE(busses.size() == 5); // three inputs, one child and the stereo output
	CHECK(busses[2].at("name") == "Extra");
	CHECK(busses[3].at("parent") == busses[2].at("id"));
	CHECK(busses[1].at("ports") == names({"Input 3", "Input 4"}));

	run(client, "bus.applyPreset", {{"direction", "input"}, {"name", "Mono"}});
	CHECK(busIds(client, "input").size() == 1);
	run(client, "history.undo");
	CHECK(busIds(client, "input").size() == 4);

	run(client, "bus.removePreset", {{"direction", "input"}, {"name", "Default"}});
	CHECK_THAT(
		reject(client, "bus.removePreset", {{"direction", "input"}, {"name", "Stereo"}}), ContainsSubstring("user"));
	CHECK_THAT(
		reject(client, "bus.applyPreset", {{"direction", "input"}, {"name", "Default"}}), ContainsSubstring("Default"));
}

TEST_CASE("two GNUbase processes on one settings folder each save bus presets and keep the other's", "[integration]")
{
	const test::TempDir dir;
	Engine first(gnubase::audio::makeBackends(), dir.path());
	Engine second(gnubase::audio::makeBackends(), dir.path());
	Client one(first);
	Client two(second);
	const auto names = [&dir]
	{
		const Json presets =
			Json::parse(test::readText(dir.path() / "settings.json")).at("values").at("audio.busPresets");
		std::vector<std::string> result;
		for (const char* direction : {"input", "output"})
		{
			const Json mine = presets.value(direction, Json::object());
			for (const auto& item : mine.items())
				result.push_back(std::string(direction) + " " + item.key());
		}
		return result;
	};

	// Each changes the presets that the file has now, not those it read when it started.
	run(one, "bus.savePreset", {{"direction", "input"}, {"name", "One"}});
	run(two, "bus.savePreset", {{"direction", "output"}, {"name", "Two"}});
	run(one, "bus.savePreset", {{"direction", "input"}, {"name", "Three"}});
	CHECK(names() == std::vector<std::string>{"input One", "input Three", "output Two"});
	run(two, "bus.removePreset", {{"direction", "input"}, {"name", "Three"}});
	CHECK(names() == std::vector<std::string>{"input One", "output Two"});
	CHECK_THAT(reject(two, "bus.removePreset", {{"direction", "input"}, {"name", "Three"}}),
		ContainsSubstring("no user bus preset Three"));

	// Both use what the file has once they changed it.
	const Json presets = run(two, "bus.presets", {{"direction", "input"}}).at("presets");
	CHECK(std::any_of(presets.begin(), presets.end(), [](const Json& p) { return p.at("name") == "One"; }));
	run(one, "bus.savePreset", {{"direction", "output"}, {"name", "Four"}});
	CHECK(run(one, "settings.get", {{"key", "audio.busPresets"}}).at("value").at("output").contains("Two"));
}

namespace
{
	// The values of the settings.changed events that came since the last call: a command's events come before its
	// result.
	std::vector<Json> settingsChanges(Client& client)
	{
		std::vector<Json> changes;
		while (const std::optional<Message> message = client.wait(std::chrono::milliseconds(0)))
			if (const auto* event = std::get_if<Event>(&*message);
				event != nullptr && event->name == "settings.changed")
				changes.push_back(event->data.at("values"));
		return changes;
	}
}

TEST_CASE("bus.savePreset and bus.removePreset send settings.changed with the user's presets", "[unit]")
{
	Engine engine;
	Client client(engine);
	settingsChanges(client);
	run(client, "bus.savePreset", {{"direction", "input"}, {"name", "Mine"}});
	const Json saved = run(client, "settings.get", {{"key", "audio.busPresets"}}).at("value");
	CHECK(saved.at("input").contains("Mine"));
	CHECK(settingsChanges(client) == std::vector<Json>{Json{{"audio.busPresets", saved}}});
	run(client, "bus.removePreset", {{"direction", "input"}, {"name", "Mine"}});
	CHECK(settingsChanges(client) ==
		std::vector<Json>{Json{{"audio.busPresets", {{"input", Json::object()}, {"output", Json::object()}}}}});
}

TEST_CASE("bus.removePreset of a preset that another GNUbase process removed takes the presets of the settings file",
	"[integration]")
{
	const test::TempDir dir;
	Engine first(gnubase::audio::makeBackends(), dir.path());
	Engine second(gnubase::audio::makeBackends(), dir.path());
	Client one(first);
	Client two(second);
	run(one, "bus.savePreset", {{"direction", "input"}, {"name", "One"}});
	run(two, "bus.savePreset", {{"direction", "output"}, {"name", "Two"}}); // the second one now has One too
	run(one, "bus.removePreset", {{"direction", "input"}, {"name", "One"}});
	const auto names = [&two]
	{
		std::vector<std::string> result;
		const Json presets = run(two, "bus.presets", {{"direction", "input"}}).at("presets");
		for (const Json& preset : presets)
			if (preset.at("kind") == "user")
				result.push_back(preset.at("name").get<std::string>());
		return result;
	};
	REQUIRE(names() == std::vector<std::string>{"One"});

	// The second one still lists it: removing it there succeeds and takes what the file has.
	settingsChanges(two);
	run(two, "bus.removePreset", {{"direction", "input"}, {"name", "One"}});
	const Json file = Json::parse(test::readText(dir.path() / "settings.json")).at("values").at("audio.busPresets");
	CHECK(run(two, "settings.get", {{"key", "audio.busPresets"}}).at("value") == file);
	CHECK(settingsChanges(two) == std::vector<Json>{Json{{"audio.busPresets", file}}});
	CHECK(names().empty());
	CHECK(file.at("output").contains("Two"));
	// Gone from both, it is no preset of the user's.
	CHECK_THAT(reject(two, "bus.removePreset", {{"direction", "input"}, {"name", "One"}}),
		ContainsSubstring("no user bus preset One"));
}

TEST_CASE("project.new gives a new project the bus configuration of the project it replaces", "[unit]")
{
	Engine engine;
	Client client(engine);
	const Json standard = busShape(client);

	// A configuration of both directions that differs from the standard busses in every way a bus has (reference
	// manual p. 44: without a Default preset, a new empty project gets the configuration that was used last).
	run(client, "bus.set",
		{{"bus", busIds(client, "input")[0]}, {"name", "Guitar"}, {"ports", names({"Input 3", "Input 4"})}});
	const ObjectId surround = addBus(client, {{"direction", "output"}, {"name", "Surround"}, {"format", "5.1"}});
	addBus(client, {{"parent", surround}, {"format", "stereo"}, {"parentChannels", {4, 5}}});
	run(client, "bus.set", {{"bus", surround}, {"mainMix", true}});
	const Json used = busShape(client);
	REQUIRE(used != standard);

	run(client, "project.new");
	CHECK(busShape(client) == used);
	// The configuration is in the user setting, so that it holds after a restart too.
	const Json recorded = run(client, "settings.get", {{"key", "audio.lastBusConfiguration"}}).at("value");
	REQUIRE(recorded.at("input").size() == 1);
	CHECK(recorded.at("input")[0].at("name") == "Guitar");
	CHECK(recorded.at("input")[0].at("ports") == names({"Input 3", "Input 4"}));
	REQUIRE(recorded.at("output").size() == 2);
	CHECK(recorded.at("output")[1].at("name") == "Surround");
	CHECK(recorded.at("output")[1].at("mainMix") == true);
	CHECK(recorded.at("output")[1].at("children")[0] ==
		Json{{"name", "Stereo (Ls Rs)"}, {"format", "stereo"}, {"parentChannels", {4, 5}}, {"volume", 0.0}});

	// The next new project gets the configuration of this one.
	run(client, "bus.set", {{"bus", busIds(client, "output")[0]}, {"name", "Monitor"}});
	const Json next = busShape(client);
	run(client, "project.new");
	CHECK(busShape(client) == next);
	CHECK(busShape(client) != used);
}

TEST_CASE("a Default bus preset wins over the last used bus configuration", "[unit]")
{
	Engine engine;
	Client client(engine);
	// The last used configuration of the inputs becomes a stereo pair, but the Default preset keeps the mono bus.
	run(client, "bus.applyPreset", {{"direction", "input"}, {"name", "Mono"}});
	run(client, "bus.savePreset", {{"direction", "input"}, {"name", "Default"}});
	run(client, "bus.applyPreset", {{"direction", "input"}, {"name", "Stereo"}});
	run(client, "bus.applyPreset", {{"direction", "output"}, {"name", "5.1"}});

	run(client, "project.new");
	const Json busses = projectList(client, "busses");
	const auto of = [&busses](const char* direction)
	{
		std::vector<std::string> result;
		for (const Json& entry : busses)
			if (entry.at("direction") == direction && entry.at("parent") == 0)
				result.push_back(entry.at("name").get<std::string>() + " " + entry.at("format").get<std::string>());
		return result;
	};
	CHECK(of("input") == std::vector<std::string>{"Mono In mono"}); // the Default preset
	CHECK(of("output") == std::vector<std::string>{"5.1 Out 5.1"}); // the last used configuration
}

TEST_CASE("the project an engine starts with has the last used bus configuration", "[integration]")
{
	const test::TempDir dir;
	Json used;
	{
		Engine engine(gnubase::audio::makeBackends(), dir.path());
		Client client(engine);
		openDevice(client, 4, 2);
		run(client, "bus.applyPreset", {{"direction", "input"}, {"name", "2 Stereo Ins"}});
		run(client, "bus.applyPreset", {{"direction", "output"}, {"name", "Mono"}});
		used = busShape(client);
		run(client, "project.new");
	}

	// The start screen's Close, headless runs and MCP clients stay in the first project, so it gets the configuration
	// the last one used (#2218).
	Engine engine(gnubase::audio::makeBackends(), dir.path());
	Client client(engine);
	CHECK(busShape(client) == used);
	CHECK(run(client, "history.get").at("steps").empty());
}

TEST_CASE("a last used bus configuration that doesn't work leaves the standard busses", "[integration]")
{
	const test::TempDir dir;
	{
		Engine engine(gnubase::audio::makeBackends(), dir.path());
		Client client(engine);
		// E.g. edited by hand, or from a build with a format this one doesn't know.
		const Json broken = Json::array({{{"name", "Future In"}, {"format", "9.1.6"}}});
		run(client, "settings.set", {{"key", "audio.lastBusConfiguration"}, {"value", {{"input", broken}}}});
	}
	Engine engine(gnubase::audio::makeBackends(), dir.path());
	Client client(engine);
	const Json busses = projectList(client, "busses");
	REQUIRE(busses.size() == 2);
	CHECK(busses[0].at("name") == "Stereo In");
	CHECK(busses[1].at("name") == "Stereo Out");
}

TEST_CASE("a mainMix that isn't true or false in the last used bus configuration counts as false", "[integration]")
{
	// Edited by hand, or stored with settings.set, whose schema only asks for an object: the engine starts with the
	// busses the configuration names, and its first output bus is the main mix, as for one without a main mix.
	const test::TempDir dir;
	{
		Engine engine(gnubase::audio::makeBackends(), dir.path());
		Client client(engine);
		const Json outputs = Json::array({{{"name", "Monitor"}, {"format", "stereo"}, {"mainMix", "yes"}},
			{{"name", "Studio"}, {"format", "mono"}, {"mainMix", 1}}});
		run(client, "settings.set", {{"key", "audio.lastBusConfiguration"}, {"value", {{"output", outputs}}}});
	}
	Engine engine(gnubase::audio::makeBackends(), dir.path());
	Client client(engine);
	const Json busses = projectList(client, "busses");
	REQUIRE(busses.size() == 3); // the input of a new project, then the two outputs
	CHECK(busses[0].at("name") == "Stereo In");
	CHECK(busses[1].at("name") == "Monitor");
	CHECK(busses[2].at("name") == "Studio");
	CHECK(busses[1].at("mainMix") == true);
	CHECK(busses[2].at("mainMix") == false);
}

TEST_CASE("project.new with a template keeps the busses of the project it replaces too", "[integration]")
{
	const test::TempDir dir;
	Engine engine(gnubase::audio::makeBackends(), dir.path());
	Client client(engine);
	run(client, "project.saveTemplate", {{"name", "Standard"}});
	run(client, "bus.set", {{"bus", busIds(client, "input")[0]}, {"name", "Guitar"}});
	run(client, "project.new", {{"template", "Standard"}});
	// The template's own busses, and the busses of the project it replaced as the last used configuration, so that
	// the next engine starts in them.
	CHECK(bus(client, busIds(client, "input")[0]).at("name") == "Stereo In");
	const Json recorded = run(client, "settings.get", {{"key", "audio.lastBusConfiguration"}}).at("value");
	REQUIRE(recorded.at("input").size() == 1);
	CHECK(recorded.at("input")[0].at("name") == "Guitar");
}

TEST_CASE("a Default bus preset that doesn't work leaves new projects their standard busses", "[unit]")
{
	Engine engine;
	Client client(engine);
	// E.g. edited by hand, or from a build with a format this one doesn't know.
	const Json broken = Json::array({{{"name", "Future In"}, {"format", "9.1.6"}}});
	run(client, "settings.set",
		{{"key", "audio.busPresets"}, {"value", {{"input", {{"Default", broken}}}, {"output", Json::object()}}}});
	run(client, "project.new");
	const Json busses = projectList(client, "busses");
	REQUIRE(busses.size() == 2);
	CHECK(busses[0].at("name") == "Stereo In");
	CHECK(busses[1].at("name") == "Stereo Out");
}

TEST_CASE("group and effect child destinations validate mappings and prevent feedback", "[unit]")
{
	const std::string type = GENERATE("group", "effect");
	Engine engine;
	Client client(engine);
	const Json parent = run(client, "track.add", {{"type", type}, {"format", "5.1"}});
	const ObjectId destination = parent.at("channel").at("id").get<ObjectId>();
	const ObjectId front = addBus(client, {{"parent", destination}});
	CHECK(bus(client, front).at("parentChannels") == Json({0, 1}));
	CHECK(bus(client, front).at("direction") == "output");
	const ObjectId rear = addBus(client, {{"parent", destination}, {"parentChannels", {4, 5}}});
	CHECK(bus(client, rear).at("name") == "Stereo (Ls Rs)");
	CHECK_THAT(
		reject(client, "bus.add", {{"parent", destination}, {"direction", "input"}}), ContainsSubstring("direction"));
	CHECK_THAT(reject(client, "bus.add", {{"parent", destination}, {"format", "5.1"}}), ContainsSubstring("fewer"));
	CHECK_THAT(reject(client, "bus.add", {{"parent", destination}, {"parentChannels", {4, 4}}}),
		ContainsSubstring("parentChannels"));
	CHECK_THAT(
		reject(client, "bus.set", {{"bus", rear}, {"ports", {"Output 1", "Output 2"}}}), ContainsSubstring("parent"));
	CHECK_THAT(reject(client, "bus.set", {{"bus", rear}, {"mainMix", true}}), ContainsSubstring("child"));
	const Json audio = run(client, "track.add", {{"type", "audio"}, {"format", "5.1"}});
	CHECK_THAT(reject(client, "bus.add", {{"parent", audio.at("channel").at("id")}}), ContainsSubstring("parent"));
	const Json source = run(client, "track.add", {{"type", "group"}});
	const Json channel = source.at("channel").at("id");
	run(client, "channel.set", {{"channel", channel}, {"output", rear}});
	const Json before = run(client, "project.get");
	CHECK_THAT(reject(client, "channel.set", {{"channel", destination}, {"output", rear}}), ContainsSubstring("loop"));
	CHECK_THAT(
		reject(client, "channel.set", {{"channel", destination}, {"output", channel}}), ContainsSubstring("loop"));
	CHECK_THAT(
		reject(client, "channel.set", {{"channel", destination}, {"sends", {{{"send", 1}, {"destination", channel}}}}}),
		ContainsSubstring("loop"));
	CHECK(run(client, "project.get") == before);
	Json looped = before;
	for (Json& item : looped.at("channels"))
		if (item.at("id") == destination)
			item["output"] = rear;
	CHECK(projectFromJson(looped).channels.at(destination).output == 0);
	// An off send participates too: source -> parent -> send -> source would feed back.
	run(client, "channel.set", {{"channel", channel}, {"output", 0}});
	run(client, "channel.set", {{"channel", destination}, {"sends", {{{"send", 1}, {"destination", channel}}}}});
	CHECK_THAT(reject(client, "channel.set", {{"channel", channel}, {"output", front}}), ContainsSubstring("loop"));
	// The mapped edge enters the channel source before the parent's inserts, rather than its final fader node.
	run(client, "plugin.insert", {{"channel", destination}, {"plugin", "builtin:gainPan"}});
	const Json nodes = run(client, "graph.get").at("nodes");
	const auto entry = std::find_if(nodes.begin(), nodes.end(),
		[&](const Json& node) { return node.at("object") == destination && node.at("kind") == "channelSource"; });
	REQUIRE(entry != nodes.end());
	const auto child =
		std::find_if(nodes.begin(), nodes.end(), [rear](const Json& node) { return node.at("object") == rear; });
	REQUIRE(child != nodes.end());
	const Json& inputs = entry->at("audioInputs");
	CHECK(std::find(inputs.begin(), inputs.end(), child - nodes.begin()) != inputs.end());
}

TEST_CASE("group child destinations follow parent removal and duplication with undo", "[unit]")
{
	Engine engine;
	Client client(engine);
	const Json folder = run(client, "track.add", {{"type", "folder"}}).at("track").at("id");
	const Json parent = run(client, "track.add", {{"type", "group"}, {"parent", folder}, {"format", "5.1"}});
	const ObjectId destination = parent.at("channel").at("id").get<ObjectId>();
	const ObjectId rear = addBus(client, {{"parent", destination}, {"parentChannels", {4, 5}}});
	const Json source = run(client, "track.add", {{"type", "audio"}, {"parent", folder}, {"output", rear}});
	run(client, "channel.set",
		{{"channel", source.at("channel").at("id")}, {"sends", {{{"send", 1}, {"destination", rear}, {"on", true}}}}});
	const Json before = run(client, "project.get");
	run(client, "track.duplicate", {{"track", folder}});
	const Json copied = run(client, "project.get");
	const Json child = copied.at("busses").back();
	CHECK(child.at("id") != rear);
	CHECK(child.at("parent") != destination);
	CHECK(child.at("parentChannels") == Json({4, 5}));
	CHECK(copied.at("channels").back().at("output") == child.at("id"));
	CHECK(copied.at("channels").back().at("sends")[0].at("destination") == child.at("id"));
	run(client, "history.undo");
	CHECK(run(client, "project.get") == before);
	run(client, "track.remove", {{"track", parent.at("track").at("id")}});
	CHECK(projectList(client, "busses").size() == 2);
	CHECK(projectList(client, "channels").back().at("output") == 0);
	run(client, "history.undo");
	CHECK(run(client, "project.get") == before);
	run(client, "bus.remove", {{"bus", rear}});
	CHECK(projectList(client, "channels").back().at("output") == 0);
	run(client, "history.undo");
	CHECK(run(client, "project.get") == before);
	const Json target = run(client, "track.add", {{"type", "audio"}}).at("channel").at("id");
	run(client, "channel.copySettings", {{"channel", source.at("channel").at("id")}});
	run(client, "channel.pasteSettings", {{"channels", {target}}});
	CHECK(projectList(client, "channels").back().at("sends")[0].at("destination") == rear);
	run(client, "channel.pasteSettings", {{"channels", {destination}}});
	const Json pasted = run(client, "project.get");
	for (const Json& item : pasted.at("channels"))
		if (item.at("id") == destination)
			CHECK(item.at("sends")[0].at("destination") == 0); // would feed back through its own child
}

TEST_CASE("group child destinations preserve mapped playback through parent processing and solo", "[integration]")
{
	Engine engine;
	Client client(engine);
	openDevice(client, 2, 8);
	const ObjectId hardware = addBus(client,
		{{"direction", "output"}, {"format", "5.1"},
			{"ports", {"Output 1", "Output 2", "Output 3", "Output 4", "Output 5", "Output 6"}}});
	const Json group = run(client, "track.add", {{"type", "group"}, {"format", "5.1"}, {"output", hardware}});
	const Json groupChannel = group.at("channel").at("id");
	const ObjectId groupRear = addBus(client, {{"parent", groupChannel}, {"parentChannels", {4, 5}}});
	const Json effect = run(client, "track.add", {{"type", "effect"}, {"format", "5.1"}, {"output", groupRear}});
	const Json effectChannel = effect.at("channel").at("id");
	const ObjectId effectFront = addBus(client, {{"parent", effectChannel}});
	const ObjectId source = addTrack(client, effectFront);
	const auto checkRear = [&](float gain)
	{
		const auto peaks = outputPeaks(client, 8);
		for (size_t i = 0; i < peaks.size(); ++i)
			if (i == 4 || i == 5)
				CHECK(sounds(peaks[i], gain));
			else
				CHECK(peaks[i] == 0.0f);
	};
	checkRear(1.0f);
	run(client, "channel.set", {{"channel", groupChannel}, {"volume", -6.0}});
	run(client, "channel.set", {{"channel", effectChannel}, {"volume", -6.0}});
	// Consume the faders' glide before measuring the settled block.
	run(client, "audio.render", {{"frames", 512}});
	checkRear(static_cast<float>(std::pow(10.0, -12.0 / 20.0)));
	run(client, "channel.set", {{"channel", source}, {"solo", true}});
	checkRear(static_cast<float>(std::pow(10.0, -12.0 / 20.0)));
	run(client, "channel.set", {{"channel", source}, {"solo", false}});
	run(client, "channel.set", {{"channel", groupChannel}, {"solo", true}});
	checkRear(static_cast<float>(std::pow(10.0, -12.0 / 20.0)));
	const Json ports = run(client, "audio.ports").at("busses");
	CHECK(ports.back().at("ports") == Json({nullptr, nullptr}));
}

TEST_CASE("group child destinations survive project files and hardware preset replacement", "[integration]")
{
	const test::TempDir dir;
	const std::string file = (dir.path() / "group-children.dawproject").u8string();
	Engine engine;
	Client client(engine);
	const Json parent = run(client, "track.add", {{"type", "effect"}, {"format", "5.1"}});
	const ObjectId destination = parent.at("channel").at("id").get<ObjectId>();
	const ObjectId rear = addBus(client, {{"parent", destination}, {"parentChannels", {4, 5}}});
	const ObjectId source = addTrack(client, rear);
	run(client, "channel.set", {{"channel", source}, {"sends", {{{"send", 1}, {"destination", rear}}}}});
	const Json before = run(client, "project.get");
	run(client, "project.save", {{"path", file}});
	run(client, "project.new");
	run(client, "project.load", {{"path", file}});
	CHECK(run(client, "project.get").at("busses") == before.at("busses"));
	CHECK(run(client, "project.get").at("channels") == before.at("channels"));
	const std::string xml = test::readZip(file).at("project.xml");
	CHECK(xml.find("destination=\"c" + std::to_string(destination) + "\"") != std::string::npos);
	CHECK(xml.find("id=\"o" + std::to_string(rear) + "\"") == std::string::npos);
	run(client, "bus.applyPreset", {{"direction", "output"}, {"name", "Stereo"}});
	CHECK(bus(client, rear).at("parent") == destination);
	CHECK(projectList(client, "channels").back().at("output") == rear);
	Json invalid = before;
	invalid.at("busses").back()["parentChannels"] = {4, 6};
	CHECK_THROWS_AS(projectFromJson(invalid), std::invalid_argument);
	invalid = before;
	invalid.at("busses").back()["parent"] = 999999;
	CHECK_THROWS_AS(projectFromJson(invalid), std::invalid_argument);
}

TEST_CASE("sends to group child destinations keep pre post gains and fade between mappings", "[integration]")
{
	const bool pre = GENERATE(false, true);
	Engine engine;
	Client client(engine);
	openDevice(client, 2, 6);
	const ObjectId hardware = addBus(client,
		{{"direction", "output"}, {"format", "5.1"},
			{"ports", {"Output 1", "Output 2", "Output 3", "Output 4", "Output 5", "Output 6"}}});
	const Json parent = run(client, "track.add", {{"type", "effect"}, {"format", "5.1"}, {"output", hardware}});
	const Json destination = parent.at("channel").at("id");
	const ObjectId front = addBus(client, {{"parent", destination}});
	const ObjectId rear = addBus(client, {{"parent", destination}, {"parentChannels", {4, 5}}});
	const ObjectId source = addTrack(client, 0);
	run(client, "channel.set",
		{{"channel", source}, {"volume", -6.0},
			{"sends", {{{"send", 1}, {"destination", rear}, {"on", true}, {"level", -6.0}, {"preFader", pre}}}}});
	const auto gain = static_cast<float>(std::pow(10.0, (pre ? -6.0 : -12.0) / 20.0));
	const auto first = outputPeaks(client, 6);
	CHECK(sounds(first[4], gain));
	CHECK(sounds(first[5], gain));
	CHECK(first[0] == 0.0f);
	run(client, "channel.set", {{"channel", source}, {"solo", true}});
	CHECK(sounds(outputPeaks(client, 6)[4], gain));
	CHECK_THAT(
		reject(client, "channel.set", {{"channel", destination}, {"sends", {{{"send", 1}, {"destination", rear}}}}}),
		ContainsSubstring("loop"));
	run(client, "channel.set", {{"channel", source}, {"sends", {{{"send", 1}, {"destination", front}}}}});
	const auto fading = outputPeaks(client, 6, 64);
	CHECK(fading[0] > 0.0f);
	CHECK(fading[4] > 0.0f);
	const auto settled = outputPeaks(client, 6);
	CHECK(sounds(settled[0], gain));
	CHECK(settled[4] == 0.0f);
	run(client, "bus.remove", {{"bus", front}});
	CHECK(projectList(client, "channels").back().at("sends")[0].at("destination") == 0);
	for (const float level : outputPeaks(client, 6))
		CHECK(level == 0.0f);
	run(client, "history.undo");
	CHECK(sounds(outputPeaks(client, 6)[0], gain));
}

TEST_CASE("parent format changes preserve valid child destinations through project save and load", "[integration]")
{
	const std::string type = GENERATE("group", "effect");
	const bool byCount = GENERATE(false, true);
	const bool rear = GENERATE(false, true);
	INFO(type << ", channels parameter: " << byCount << ", rear mapping: " << rear);
	const test::TempDir dir;
	const std::string file = (dir.path() / "parent-format.dawproject").u8string();
	Engine engine;
	Client client(engine);
	const Json parent = run(client, "track.add", {{"type", type}, {"format", "5.1"}}).at("channel").at("id");
	if (rear)
		addBus(client, {{"parent", parent}}); // a compatible first child must not hide an invalid later child
	const ObjectId child = addBus(client, {{"parent", parent}, {"parentChannels", rear ? Json({4, 5}) : Json({0, 1})}});
	addTrack(client, child);
	const Json before = run(client, "project.get");
	Json change = {{"channel", parent}, {"volume", -9.0}};
	change[byCount ? "channels" : "format"] = byCount ? Json(rear ? 4 : 2) : Json(rear ? "quadro" : "stereo");
	// Front children become as wide as the parent; rear children lose their mapped indices even while smaller.
	const Result result = client.call("channel.set", change);
	CHECK(!result.ok());
	CHECK_THAT(result.error, ContainsSubstring("child"));
	CHECK(run(client, "project.get") == before);
	const auto roundTrip = [&](const Json& expected)
	{
		run(client, "project.save", {{"path", file}});
		run(client, "project.new");
		run(client, "project.load", {{"path", file}});
		const Json loaded = run(client, "project.get");
		CHECK(loaded.at("channels") == expected.at("channels"));
		CHECK(loaded.at("busses") == expected.at("busses"));
		run(client, "graph.get");
	};
	roundTrip(before);
	// A compatible format change keeps the mapping and is an ordinary undo step.
	change = {{"channel", parent}};
	change[byCount ? "channels" : "format"] = byCount ? Json(8) : Json("7.1");
	run(client, "channel.set", change);
	const Json expanded = run(client, "project.get");
	CHECK(expanded.at("busses") == before.at("busses"));
	run(client, "history.undo");
	CHECK(run(client, "project.get").at("channels") == before.at("channels"));
	run(client, "history.redo");
	CHECK(run(client, "project.get").at("channels") == expanded.at("channels"));
	roundTrip(expanded);
}

TEST_CASE("bus configurations preserve parent and child strip sections", "[integration]")
{
	const test::TempDir settings;
	const auto sections = [](Client& client)
	{
		Json result = Json::object();
		for (const Json& entry : projectList(client, "busses"))
		{
			const std::string key =
				entry.at("direction").get<std::string>() + "/" + entry.at("name").get<std::string>();
			result[key] = {{"pre", entry.at("pre")}, {"eq", entry.at("eq")}, {"strip", entry.at("strip")}};
		}
		return result;
	};
	Json expected;
	{
		Engine engine(gnubase::audio::makeBackends(), settings.path());
		Client client(engine);
		for (const char* direction : {"input", "output"})
		{
			const ObjectId parent = busIds(client, direction)[0];
			const ObjectId child = addBus(client, {{"parent", parent}, {"format", "mono"}, {"parentChannels", {1}}});
			run(client, "bus.set",
				{{"bus", parent}, {"pre", {{"gain", 6.5}, {"phase", true}}},
					{"eq", {{"bands", {{{"band", 4}, {"on", true}, {"gain", -3.0}}}}}},
					{"strip", {{"compressor", {{"on", true}, {"ratio", 2.0}}}}}});
			run(client, "bus.set",
				{{"bus", child}, {"pre", {{"gain", -3.0}, {"highCut", {{"slope", 48}}}}},
					{"strip", {{"gate", {{"on", true}, {"threshold", -30.0}}}}}});
			run(client, "bus.savePreset", {{"direction", direction}, {"name", "Processing"}});
		}
		expected = sections(client);
		for (const char* direction : {"input", "output"})
			run(client, "bus.applyPreset", {{"direction", direction}, {"name", "Mono"}});
		for (const char* direction : {"input", "output"})
			run(client, "bus.applyPreset", {{"direction", direction}, {"name", "Processing"}});
		CHECK(sections(client) == expected);
		run(client, "history.undo");
		CHECK(bus(client, busIds(client, "output")[0]).at("pre").at("gain") == 0.0);
		run(client, "history.redo");
		CHECK(sections(client) == expected);
		// With no Default preset, New uses the last used configuration, including its child busses.
		run(client, "project.new");
		CHECK(sections(client) == expected);
	}
	Engine reopened(gnubase::audio::makeBackends(), settings.path());
	Client client(reopened);
	CHECK(sections(client) == expected);
	for (const char* direction : {"input", "output"})
	{
		run(client, "bus.savePreset", {{"direction", direction}, {"name", "Default"}});
		run(client, "bus.applyPreset", {{"direction", direction}, {"name", "Mono"}});
	}
	// Default wins over the new last used Mono configuration, including parent and child sections.
	run(client, "project.new");
	CHECK(sections(client) == expected);
}

TEST_CASE("bus configuration section validation is atomic and old presets default to bypass", "[integration]")
{
	Engine engine;
	Client client(engine);
	const Json before = run(client, "project.get");
	const Json invalid = Json::array({{{"name", "Invalid"}, {"format", "mono"}, {"pre", {{"gain", 25.0}}}}});
	run(client, "settings.set", {{"key", "audio.busPresets"}, {"value", {{"input", {{"Invalid", invalid}}}}}});
	CHECK_THAT(
		reject(client, "bus.applyPreset", {{"direction", "input"}, {"name", "Invalid"}}), ContainsSubstring("pre"));
	CHECK(run(client, "project.get") == before);
	// Standard and old user presets have no section objects: loading them clears a bus's previous settings.
	run(client, "bus.set", {{"bus", busIds(client, "input")[0]}, {"pre", {{"gain", 12.0}}}});
	run(client, "bus.applyPreset", {{"direction", "input"}, {"name", "Mono"}});
	const Json loaded = bus(client, busIds(client, "input")[0]);
	CHECK(loaded.at("pre").at("gain") == 0.0);
	CHECK(loaded.at("pre").at("phase") == false);
	CHECK(loaded.at("strip").at("limiter").at("on") == false);
}
