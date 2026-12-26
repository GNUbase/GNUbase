// SPDX-License-Identifier: GPL-3.0-or-later
#include "engine/audio/automation.h"
#include "engine/audio/sequencer.h"
#include "engine/document/document.h"
#include "engine/document/rendersnapshot.h"
#include "engine/engine.h"
#include "engine/graph/graph.h"
#include "engine/midi/midivalues.h"
#include "platform/audio/device.h"
#include "testutils/testutils.h"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <utility>
#include <vector>

using namespace gnubase::engine;
using Catch::Approx;
using Catch::Matchers::ContainsSubstring;

namespace
{
	constexpr double g_pi = 3.14159265358979323846;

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

	// An audio track that passes a sine from the dummy device's input to the stereo output, so the output shows
	// what its fader and panner do. A mono track gets the sine from a mono input bus.
	class Mixer
	{
	public:
		explicit Mixer(const char* format = "stereo")
		{
			run(client, "audio.setDevice",
				{{"blockSize", 64}, {"inputChannels", 3}, {"outputChannels", 8}, {"captureSeconds", 1},
					{"input", {{"processor", "sine"}, {"parameters", {{"Frequency", 441.0}, {"Level", 0.5}}}}}});
			channel = run(client, "track.add", {{"type", "audio"}, {"format", format}})
						  .at("channel")
						  .at("id")
						  .get<ObjectId>();
			if (std::string(format) == "mono")
			{
				const Json bus = run(client, "bus.add", {{"direction", "input"}, {"name", "Mono In"}, {"channels", 1}});
				set({{"input", bus.at("bus").at("id")}});
			}
		}

		Json set(Json parameters)
		{
			parameters["channel"] = channel;
			return run(client, "channel.set", parameters).at("channel");
		}

		// What a device output channel got from the start.
		std::vector<float> output(int index, int64_t frames)
		{
			return run(client, "audio.capture", {{"channel", index}, {"start", 0}, {"frames", frames}})
				.at("samples")
				.get<std::vector<float>>();
		}

		Engine engine;
		Client client{engine};
		ObjectId channel = 0;
	};

	// The sine the input carries, as a stereo track passes it on.
	const std::vector<float>& sine()
	{
		static const std::vector<float> samples = []
		{
			Mixer mixer;
			run(mixer.client, "audio.render", {{"frames", 2000}});
			return mixer.output(0, 2000);
		}();
		return samples;
	}

	// The project's main mix, the default output bus.
	ObjectId mainMix(Client& client)
	{
		const Json project = run(client, "project.get");
		for (const Json& entry : project.at("busses"))
			if (entry.at("mainMix") == true)
				return entry.at("id").get<ObjectId>();
		return 0;
	}

	// Whether every frame of an output is the sine times the gain at that frame.
	void checkGain(const std::vector<float>& output, const std::function<double(size_t)>& gainAt, size_t from = 0)
	{
		size_t wrong = 0;
		size_t first = 0;
		for (size_t i = from; i < output.size(); ++i)
			if (std::abs(output[i] - (sine()[i] * gainAt(i))) > 1e-6 && wrong++ == 0)
				first = i;
		INFO(wrong << " wrong frames, the first at " << first << ": " << output[first] << " instead of "
				   << sine()[first] * gainAt(first));
		CHECK(wrong == 0);
	}

	void checkGain(const std::vector<float>& output, double constant)
	{
		checkGain(output, [constant](size_t) { return constant; });
	}
}

TEST_CASE("pan laws attenuate the center and keep the sides at 0 dB", "[unit]")
{
	const std::pair<PanLaw, double> laws[] = {{PanLaw::Off, 1.0}, {PanLaw::Minus3, gain(-3.0)},
		{PanLaw::Minus4Point5, gain(-4.5)}, {PanLaw::Minus6, gain(-6.0)}, {PanLaw::EqualPower, std::sqrt(0.5)}};
	for (const auto& [law, center] : laws)
	{
		INFO(panLawName(law));
		CHECK(panLawFromName(panLawName(law)) == law);
		CHECK(panGains(law, 0.0).first == Approx(center));
		CHECK(panGains(law, 0.0).second == Approx(center));
		CHECK(panGains(law, -1.0) == std::pair<double, double>{1.0, 0.0});
		CHECK(panGains(law, 1.0).first == Approx(0.0).margin(1e-12));
		CHECK(panGains(law, 1.0).second == 1.0);
		// Panning to the right, the left side only gets quieter and the right side only louder.
		for (int step = 0; step < 16; ++step)
		{
			const double pan = -1.0 + (step / 8.0);
			CHECK(panGains(law, pan + 0.125).first <= panGains(law, pan).first);
			CHECK(panGains(law, pan + 0.125).second >= panGains(law, pan).second);
		}
	}
	for (int step = 0; step <= 8; ++step)
	{
		const auto [left, right] = panGains(PanLaw::EqualPower, -1.0 + (step / 4.0));
		CHECK((left * left) + (right * right) == Approx(1.0));
	}
	CHECK(panLawFromName("-2dB") == std::nullopt);
}

namespace
{
	ObjectId idIn(const Json& result, const char* object)
	{
		return result.at(object).at("id").get<ObjectId>();
	}

	// A project at +12 dB with every kind of level above +6 dB (#2956): an audio track's fader, send, cue send, volume
	// and send level lanes, the main mix and a side-chain source of an insert.
	class LoudProject
	{
	public:
		LoudProject() : engine(gnubase::audio::makeBackends(), dir.path() / "settings"), client(engine)
		{
			run(client, "project.set", {{"maxVolume", 12.0}});
			run(client, "cue.add");
			const Json effect = run(client, "track.add", {{"type", "effect"}, {"name", "FX"}});
			const Json audio = run(client, "track.add", {{"type", "audio"}, {"name", "Loud"}, {"timeBase", "linear"}});
			track = idIn(audio, "track");
			run(client, "channel.set",
				{{"channel", audio.at("channel").at("id")}, {"volume", 10.0}, {"pre", {{"gain", 4.0}}},
					{"sends", {{{"send", 1}, {"destination", effect.at("channel").at("id")}, {"level", 10.0}}}},
					{"cueSends", {{{"cue", 1}, {"on", true}, {"level", 10.0}}}}});
			for (const Json& target : {Json{{"type", "volume"}}, Json{{"type", "sendLevel"}, {"number", 1}}})
			{
				const ObjectId lane =
					idIn(run(client, "automationLane.add", {{"track", track}, {"target", target}}), "lane");
				run(client, "automationPoint.add",
					{{"lane", lane},
						{"points", {{{"position", 0}, {"value", 9.0}}, {{"position", 24000}, {"value", -3.0}}}}});
			}
			const Json project = run(client, "project.get");
			for (const Json& bus : project.at("busses"))
				if (bus.at("mainMix") == true)
					run(client, "bus.set", {{"bus", bus.at("id")}, {"volume", 12.0}});
			const ObjectId slot = idIn(run(client, "plugin.insert",
										   {{"channel", effect.at("channel").at("id")}, {"plugin", "builtin:gainPan"}}),
				"slot");
			run(client, "plugin.set",
				{{"slot", slot},
					{"sideChain", Json::array({{{"channel", audio.at("channel").at("id")}, {"level", 10.0}}})}});
		}

		// The highest of the project's levels, of each kind.
		static std::vector<double> highest(const Json& project)
		{
			std::vector<double> levels(6, -1000.0);
			const auto count = [&levels](size_t kind, const Json& level)
			{ levels[kind] = std::max(levels[kind], level.get<double>()); };
			for (const Json& bus : project.at("busses"))
				count(0, bus.at("volume"));
			for (const Json& channel : project.at("channels"))
			{
				if (channel.contains("volume"))
					count(1, channel.at("volume"));
				for (const Json& send : channel.value("sends", Json::array()))
					count(2, send.at("level"));
				for (const Json& send : channel.value("cueSends", Json::array()))
					count(3, send.at("level"));
			}
			for (const Json& lane : project.at("automation"))
				for (const Json& point : lane.at("points"))
					count(4, point.at("value"));
			for (const Json& slot : project.at("slots"))
				for (const Json& source : slot.value("sideChain", Json::array()))
					count(5, source.at("level"));
			return levels;
		}

		// Saves the project and opens it again: nothing of it changed.
		void checkReopens()
		{
			const std::string file = (dir.path() / "Reopened.dawproject").u8string();
			const Json before = run(client, "project.get");
			run(client, "project.save", {{"path", file}});
			run(client, "project.new");
			CHECK(run(client, "project.load", {{"path", file}}).at("warnings") == Json::array());
			CHECK(run(client, "project.get") == before);
		}

		gnubase::test::TempDir dir;
		Engine engine;
		Client client;
		ObjectId track = 0;
	};
}

TEST_CASE("a lower maximum volume brings every level down to it, and pasted automation stays below it", "[integration]")
{
	LoudProject loud;
	Client& client = loud.client;
	const std::vector<double> before = {12.0, 10.0, 10.0, 10.0, 9.0, 10.0};
	const std::vector<double> lowered(6, 6.0);
	REQUIRE(LoudProject::highest(run(client, "project.get")) == before);
	const bool range = GENERATE(true, false);
	CAPTURE(range);
	if (range)
		run(client, "range.copy", {{"start", 0}, {"end", 48000}, {"tracks", {loud.track}}});
	else
		run(client, "automation.copy", {{"tracks", {loud.track}}, {"start", 0}, {"end", 48000}});

	run(client, "project.set", {{"maxVolume", 6.0}});
	CHECK(LoudProject::highest(run(client, "project.get")) == lowered);
	run(client, "history.undo"); // one step
	CHECK(LoudProject::highest(run(client, "project.get")) == before);
	run(client, "history.redo");

	if (range)
		run(client, "range.paste", {{"position", 96000}});
	else
		run(client, "automation.paste", {{"tracks", {loud.track}}, {"start", 96000}, {"end", 144000}});
	const Json pasted = run(client, "project.get");
	CHECK(LoudProject::highest(pasted) == lowered);
	for (const Json& lane : pasted.at("automation"))
	{
		const Json& points = lane.at("points");
		CHECK(std::any_of(points.begin(), points.end(),
			[](const Json& point) { return point.at("position") == 96000 && point.at("value") == 6.0; }));
	}
	loud.checkReopens();
}

TEST_CASE("tracks from a louder project come in below the maximum volume", "[integration]")
{
	LoudProject loud;
	Client& client = loud.client;
	const std::string archive = (loud.dir.path() / "Loud.dawproject").u8string();
	run(client, "track.export", {{"tracks", {loud.track}}, {"path", archive}});
	run(client, "track.savePreset", {{"tracks", {loud.track}}, {"name", "Loud"}});
	run(client, "project.new");
	const bool preset = GENERATE(true, false);
	CAPTURE(preset);
	if (preset)
		run(client, "track.addFromPreset", {{"name", "Loud"}});
	else
		run(client, "track.import", {{"path", archive}});
	const std::vector<double> levels = LoudProject::highest(run(client, "project.get"));
	CHECK(levels[1] == 6.0);
	CHECK(levels[2] == 6.0);
	CHECK(levels[3] == 6.0);
	if (!preset)
		CHECK(levels[4] == 6.0);
	loud.checkReopens();
}

TEST_CASE(
	"a project file with levels above its maximum volume loads whole, with them lowered and warnings", "[integration]")
{
	LoudProject loud;
	Client& client = loud.client;
	const std::string file = (loud.dir.path() / "Loud.dawproject").u8string();
	run(client, "project.save", {{"path", file}});
	run(client, "project.set", {{"maxVolume", 6.0}});
	const Json expected = run(client, "project.get");

	// As a file saved before the levels came down with the maximum.
	std::map<std::string, std::string> entries = gnubase::test::readZip(file);
	Json extension = Json::parse(entries.at("gnubase.json"));
	extension.at("project")["maxVolume"] = 6.0;
	entries["gnubase.json"] = extension.dump();
	gnubase::test::writeZip(file, entries);
	const Json warnings = run(client, "project.load", {{"path", file}}).at("warnings");
	CHECK(run(client, "project.get") == expected);
	INFO(warnings.dump(1));
	CHECK(warnings.size() == 7); // one per level and lane
	for (const char* text : {"bus", "volume was set from 10 to 6 dB", "send 1 level", "cue send 1 level",
			 "automation lane", "side-chain level"})
		CHECK_THAT(warnings.dump(), ContainsSubstring(text));
	CHECK(run(client, "project.save").at("original").is_null()); // nothing was lost
}

TEST_CASE("a channel's volume scales its output; the project's maximum volume clamps it", "[integration]")
{
	Mixer mixer;
	CHECK(mixer.set({{"volume", -6.0}}).at("volume") == -6.0);
	run(mixer.client, "audio.render", {{"frames", 2000}});
	checkGain(mixer.output(0, 2000), gain(-6.0));
	checkGain(mixer.output(1, 2000), gain(-6.0));

	CHECK(mixer.set({{"volume", 10.0}}).at("volume") == 6.0);
	run(mixer.client, "project.set", {{"maxVolume", 12.0}});
	CHECK(run(mixer.client, "project.get").at("maxVolume") == 12.0);
	CHECK(mixer.set({{"volume", 10.0}}).at("volume") == 10.0);
	// A lower maximum turns faders above it down, in the same undo step.
	run(mixer.client, "project.set", {{"maxVolume", 6.0}});
	CHECK(run(mixer.client, "project.get").at("channels")[0].at("volume") == 6.0);
	run(mixer.client, "history.undo");
	const Json project = run(mixer.client, "project.get");
	CHECK(project.at("maxVolume") == 12.0);
	CHECK(project.at("channels")[0].at("volume") == 10.0);
	CHECK_THAT(reject(mixer.client, "project.set", {{"maxVolume", 9.0}}), ContainsSubstring("maxVolume"));

	// Volume automation comes down too (#961), so that the project, saved, opens with GNUbase's own data: points
	// above the fader top would make it fall back to project.xml.
	const gnubase::test::TempDir dir;
	const std::filesystem::path file = dir.path() / "Loud.dawproject";
	run(mixer.client, "project.set", {{"maxVolume", 12.0}});
	const Json channel = run(mixer.client, "project.get").at("channels")[0];
	run(mixer.client, "channel.set", {{"channel", channel.at("id")}, {"pre", {{"gain", 4.0}}}});
	const Json lane =
		run(mixer.client, "automationLane.add", {{"track", channel.at("track")}, {"target", {{"type", "volume"}}}})
			.at("lane");
	run(mixer.client, "automationPoint.add",
		{{"lane", lane.at("id")},
			{"points", {{{"position", 0}, {"value", 10.0}}, {{"position", 960}, {"value", -3.0}}}}});
	run(mixer.client, "project.set", {{"maxVolume", 6.0}});
	CHECK(run(mixer.client, "project.get").at("automation")[0].at("points")[0].at("value") == 6.0);
	run(mixer.client, "project.save", {{"path", file.u8string()}});
	run(mixer.client, "project.new");
	run(mixer.client, "project.load", {{"path", file.u8string()}});
	const Json reopened = run(mixer.client, "project.get");
	CHECK(reopened.at("channels")[0].at("pre").at("gain") == 4.0); // GNUbase's own data, not project.xml's
	REQUIRE(reopened.at("automation").size() == 1);
	CHECK(reopened.at("automation")[0].at("points")[0].at("value") == 6.0);
	CHECK(reopened.at("automation")[0].at("points")[1].at("value") == -3.0);

	// The bottom of the fader is silence.
	Mixer silent;
	silent.set({{"volume", -200.0}});
	CHECK(run(silent.client, "project.get").at("channels")[0].at("volume") == -144.0);
	run(silent.client, "audio.render", {{"frames", 500}});
	checkGain(silent.output(0, 500), 0.0);
}

TEST_CASE("a mono channel pans onto a stereo bus with the project's pan law", "[integration]")
{
	const std::pair<const char*, double> laws[] = {{"0dB", 1.0}, {"-3dB", gain(-3.0)}, {"-4.5dB", gain(-4.5)},
		{"-6dB", gain(-6.0)}, {"equalPower", std::sqrt(0.5)}};
	for (const auto& [law, center] : laws)
	{
		INFO(law);
		Mixer mixer("mono");
		run(mixer.client, "project.set", {{"panLaw", law}});
		CHECK(run(mixer.client, "project.get").at("panLaw") == law);
		run(mixer.client, "audio.render", {{"frames", 1000}});
		checkGain(mixer.output(0, 1000), center);
		checkGain(mixer.output(1, 1000), center);
	}

	// Hard left: the right side is silent and the left at 0 dB.
	Mixer left("mono");
	left.set({{"pan", -1.0}});
	run(left.client, "audio.render", {{"frames", 1000}});
	checkGain(left.output(0, 1000), 1.0);
	checkGain(left.output(1, 1000), 0.0);

	// Halfway right with equal power: cos and sin of 3/8 pi.
	Mixer right("mono");
	run(right.client, "project.set", {{"panLaw", "equalPower"}});
	right.set({{"pan", 0.5}});
	run(right.client, "audio.render", {{"frames", 1000}});
	checkGain(right.output(0, 1000), std::cos(0.375 * g_pi));
	checkGain(right.output(1, 1000), std::sin(0.375 * g_pi));
}

TEST_CASE("stereo channels pan with the balance or the combined panner; pan bypass centers them", "[integration]")
{
	// Balance hard left: the right side is silent, the left unchanged.
	Mixer balance;
	CHECK(balance.set({{"pan", -1.0}}).at("panner") == "balance");
	run(balance.client, "audio.render", {{"frames", 1000}});
	checkGain(balance.output(0, 1000), 1.0);
	checkGain(balance.output(1, 1000), 0.0);

	// Combined, both positions at the center: left and right sum to mono at the pan law's center, on both sides.
	Mixer combined;
	const Json settings = combined.set({{"panner", "combined"}, {"panLeft", 0.0}, {"panRight", 0.0}});
	CHECK(settings.at("panLeft") == 0.0);
	run(combined.client, "audio.render", {{"frames", 1000}});
	checkGain(combined.output(0, 1000), 2.0 * gain(-3.0));
	checkGain(combined.output(1, 1000), 2.0 * gain(-3.0));

	// Combined at its defaults, hard left and hard right: unchanged.
	Mixer wide;
	CHECK(wide.set({{"panner", "combined"}}).at("panRight") == 1.0);
	run(wide.client, "audio.render", {{"frames", 1000}});
	checkGain(wide.output(0, 1000), 1.0);
	checkGain(wide.output(1, 1000), 1.0);

	// Bypassed, a stereo channel plays hard left and right, a mono one at the center.
	Mixer stereo;
	stereo.set({{"pan", -1.0}, {"panBypass", true}});
	run(stereo.client, "audio.render", {{"frames", 1000}});
	checkGain(stereo.output(1, 1000), 1.0);
	Mixer mono("mono");
	mono.set({{"pan", -1.0}, {"panBypass", true}});
	run(mono.client, "audio.render", {{"frames", 1000}});
	checkGain(mono.output(0, 1000), gain(-3.0));
	checkGain(mono.output(1, 1000), gain(-3.0));

	CHECK_THAT(reject(mono.client, "channel.set", {{"channel", mono.channel}, {"panner", "combined"}}),
		ContainsSubstring("stereo"));
	CHECK_THAT(reject(mono.client, "channel.set", {{"channel", mono.channel}, {"panLeft", 2.0}}),
		ContainsSubstring("panLeft"));
}

TEST_CASE("a mono channel pans over the front speakers of a 5.1 bus", "[integration]")
{
	// Hard left on a 5.1 bus (device outputs 2 to 7) it plays on L; surround_tests.cpp has the rest of the room.
	Mixer mixer("mono");
	const Json bus = run(mixer.client, "bus.add", {{"direction", "output"}, {"name", "5.1 Out"}, {"format", "5.1"}});
	mixer.set({{"output", bus.at("bus").at("id")}, {"pan", -1.0}});
	run(mixer.client, "audio.render", {{"frames", 1000}});
	for (int channel = 0; channel < 8; ++channel)
	{
		INFO("output " << channel);
		checkGain(mixer.output(channel, 1000), channel == 2 ? 1.0 : 0.0);
	}
}

TEST_CASE("volume and pan changes during playback ramp instead of jumping", "[integration]")
{
	Mixer mixer;
	run(mixer.client, "transport.play");
	run(mixer.client, "audio.render", {{"frames", 1024}});
	mixer.set({{"volume", -20.0}});
	run(mixer.client, "audio.render", {{"frames", 976}});
	// From the first frame after the change, the gain moves in a straight line for 5 ms (240 frames at 48 kHz).
	const double target = gain(-20.0);
	checkGain(mixer.output(0, 2000),
		[target](size_t i)
		{
			if (i < 1024)
				return 1.0;
			const double x = std::min(1.0, static_cast<double>(i - 1024) / 240.0);
			return 1.0 + ((target - 1.0) * x);
		});
}

TEST_CASE("a bus's fader change during playback ramps instead of jumping", "[integration]")
{
	Mixer mixer;
	const ObjectId out = mainMix(mixer.client);
	run(mixer.client, "transport.play");
	run(mixer.client, "audio.render", {{"frames", 1024}});
	run(mixer.client, "bus.set", {{"bus", out}, {"volume", -20.0}});
	run(mixer.client, "audio.render", {{"frames", 976}});
	// From the first frame after the change, the gain moves in a straight line for 5 ms (240 frames at 48 kHz).
	const double target = gain(-20.0);
	checkGain(mixer.output(0, 2000),
		[target](size_t i)
		{
			if (i < 1024)
				return 1.0;
			const double x = std::min(1.0, static_cast<double>(i - 1024) / 240.0);
			return 1.0 + ((target - 1.0) * x);
		});
}

TEST_CASE("a bus pre gain glides across graph rebuilds without restarting its ramp", "[integration]")
{
	for (const std::string direction : {"input", "output"})
	{
		Mixer mixer;
		ObjectId busId = 0;
		const Json project = run(mixer.client, "project.get");
		for (const Json& bus : project.at("busses"))
			if (bus.at("direction") == direction)
				busId = bus.at("id").get<ObjectId>();
		REQUIRE(busId != 0);
		run(mixer.client, "transport.play");
		run(mixer.client, "audio.render", {{"frames", 1024}});
		run(mixer.client, "bus.set", {{"bus", busId}, {"pre", {{"gain", -20.0}}}});
		run(mixer.client, "audio.render", {{"frames", 64}});
		run(mixer.client, "bus.set", {{"bus", busId}, {"name", "Renamed"}});
		run(mixer.client, "audio.render", {{"frames", 912}});
		const double target = gain(-20.0);
		checkGain(mixer.output(0, 2000),
			[target](size_t i)
			{
				if (i < 1024)
					return 1.0;
				return 1.0 + ((target - 1.0) * std::min(1.0, static_cast<double>(i - 1024) / 240.0));
			});
	}
}

TEST_CASE("pan law, maximum volume, panner settings and MIDI volume and pan are saved and undone", "[integration]")
{
	Mixer mixer;
	const Json midi = run(mixer.client, "track.add", {{"type", "midi"}}).at("channel");
	run(mixer.client, "channel.set", {{"channel", midi.at("id")}, {"midiVolume", 70}, {"midiPan", 100}});
	run(mixer.client, "project.set", {{"panLaw", "-6dB"}, {"maxVolume", 12.0}});
	mixer.set({{"panner", "combined"}, {"panLeft", -0.5}, {"panRight", 0.25}, {"panBypass", true}, {"volume", 9.0}});
	const Json before = run(mixer.client, "project.get");
	CHECK(before.at("panLaw") == "-6dB");

	run(mixer.client, "history.undo");
	const Json undone = run(mixer.client, "project.get").at("channels")[0];
	CHECK(undone.at("panner") == "balance");
	CHECK(undone.at("panBypass") == false);
	run(mixer.client, "history.redo");
	CHECK(run(mixer.client, "project.get") == before);

	const gnubase::test::TempDir dir;
	const std::string file = (dir.path() / "mix.dawproject").u8string();
	run(mixer.client, "project.save", {{"path", file}});
	run(mixer.client, "project.new");
	CHECK(run(mixer.client, "project.get").at("panLaw") == "-3dB");
	run(mixer.client, "project.load", {{"path", file}});
	CHECK(run(mixer.client, "project.get") == before);
}

TEST_CASE("muted channels and channels silenced by another's solo are silent, gliding over 5 ms", "[integration]")
{
	// Two tracks play the sine: twice the sine at the output.
	const auto twoTracks = [](Mixer& mixer)
	{ return run(mixer.client, "track.add", {{"type", "audio"}}).at("channel").at("id").get<ObjectId>(); };
	Mixer both;
	twoTracks(both);
	run(both.client, "audio.render", {{"frames", 1000}});
	checkGain(both.output(0, 1000), 2.0);

	Mixer muted;
	twoTracks(muted);
	muted.set({{"mute", true}});
	run(muted.client, "audio.render", {{"frames", 1000}});
	checkGain(muted.output(0, 1000), 1.0);

	// A mono channel's panner makes it stereo: muted, both sides are silent, not only the left.
	Mixer mono("mono");
	run(mono.client, "audio.render", {{"frames", 1000}});
	checkGain(mono.output(1, 1000), gain(-3.0));
	mono.set({{"mute", true}});
	run(mono.client, "audio.render", {{"frames", 1000}});
	const std::vector<float> left = mono.output(0, 2000);
	const std::vector<float> right = mono.output(1, 2000);
	CHECK(std::all_of(left.begin() + 1300, left.end(), [](float sample) { return sample == 0.0f; }));
	CHECK(std::all_of(right.begin() + 1300, right.end(), [](float sample) { return sample == 0.0f; }));

	Mixer soloed;
	const ObjectId other = twoTracks(soloed);
	run(soloed.client, "channel.set", {{"channel", other}, {"solo", true}});
	run(soloed.client, "audio.render", {{"frames", 1000}});
	checkGain(soloed.output(0, 1000), 1.0);

	// Muting while playing glides the fader's mute to silence over 5 ms (240 frames) from the next block on, as mute
	// automation does, and unmuting back.
	Mixer gliding;
	run(gliding.client, "audio.render", {{"frames", 128}});
	gliding.set({{"mute", true}});
	run(gliding.client, "audio.render", {{"frames", 384}});
	gliding.set({{"mute", false}});
	run(gliding.client, "audio.render", {{"frames", 384}});
	checkGain(gliding.output(0, 896),
		[](size_t i)
		{
			if (i < 128)
				return 1.0;
			if (i < 368)
				return 1.0 - (static_cast<double>(i - 128) / 240.0);
			if (i < 512)
				return 0.0;
			if (i < 752)
				return static_cast<double>(i - 512) / 240.0;
			return 1.0;
		});
	// Soloing another channel still glides over a block.
	Mixer soloGlide;
	const ObjectId soloist = twoTracks(soloGlide);
	run(soloGlide.client, "audio.render", {{"frames", 128}});
	run(soloGlide.client, "channel.set", {{"channel", soloist}, {"solo", true}});
	run(soloGlide.client, "audio.render", {{"frames", 128}});
	checkGain(soloGlide.output(0, 256),
		[](size_t i) { return i < 128 ? 2.0 : 1.0 + (i < 192 ? 1.0 - (static_cast<double>(i - 127) / 64.0) : 0.0); });
}

TEST_CASE("listening channels play on the main mix after their fader, the rest of the mix turned down to the listen "
		  "dim, gliding over a block",
	"[integration]")
{
	Mixer mixer;
	const ObjectId other = run(mixer.client, "track.add", {{"type", "audio"}}).at("channel").at("id").get<ObjectId>();
	run(mixer.client, "channel.set", {{"channel", other}, {"volume", -20.0}, {"listen", true}});
	const double listened = gain(-20.0);
	const double mix = 1.0 + listened; // both tracks
	// The dim is silence by default: over the first block of 64 frames the mix glides out and the listening channel
	// glides in, so it stays as loud as it was.
	run(mixer.client, "audio.render", {{"frames", 128}});
	// Another dim and listen level glide in the next block.
	run(mixer.client, "settings.set", {{"key", "audio.listenDim"}, {"value", -6.0}});
	run(mixer.client, "settings.set", {{"key", "audio.listenLevel"}, {"value", 6.0}});
	run(mixer.client, "audio.render", {{"frames", 128}});
	// Once no channel listens, the mix glides back and the listening channel out.
	CHECK(run(mixer.client, "channel.deactivateAll", {{"state", "listen"}}).at("channels") == Json::array({other}));
	run(mixer.client, "audio.render", {{"frames", 128}});
	// It glides in again, and a second channel that starts to listen glides in beside it.
	run(mixer.client, "channel.set", {{"channel", other}, {"listen", true}});
	run(mixer.client, "audio.render", {{"frames", 128}});
	mixer.set({{"listen", true}});
	run(mixer.client, "audio.render", {{"frames", 128}});
	const double dim = gain(-6.0);
	const double level = gain(6.0);
	checkGain(mixer.output(0, 640),
		[&](size_t i)
		{
			const double in = std::min(1.0, static_cast<double>((i % 128) + 1) / 64.0); // through a block's glide
			const double out = 1.0 - in;
			if (i < 128)
				return (mix * out) + (listened * in);
			if (i < 256)
				return (mix * dim * in) + (listened * (1.0 + ((level - 1.0) * in)));
			if (i < 384)
				return (mix * (dim + ((1.0 - dim) * in))) + (listened * level * out);
			if (i < 512)
				return (mix * (1.0 + ((dim - 1.0) * in))) + (listened * level * in);
			return (mix * dim) + (listened * level) + (level * in);
		});
}

TEST_CASE("a MIDI channel's volume and pan reach its instrument as CC 7 and CC 10", "[unit]")
{
	// Through channel.set into the render snapshot.
	Engine engine;
	Client client(engine);
	const Json midi = run(client, "track.add", {{"type", "midi"}}).at("channel");
	CHECK(midi.at("midiVolume").is_null());
	const auto id = midi.at("id").get<ObjectId>();
	const Json set = run(client, "channel.set", {{"channel", id}, {"midiVolume", 90}, {"midiPan", 32}}).at("channel");
	CHECK(set.at("midiVolume") == 90);
	CHECK(set.at("midiPan") == 32);
	const ObjectId audio = run(client, "track.add", {{"type", "audio"}}).at("channel").at("id").get<ObjectId>();
	CHECK_THAT(reject(client, "channel.set", {{"channel", audio}, {"midiVolume", 90}}),
		ContainsSubstring("only MIDI channels"));
	CHECK_THAT(reject(client, "channel.set", {{"channel", id}, {"midiPan", 128}}), ContainsSubstring("midiPan"));
	CHECK_THAT(reject(client, "channel.set", {{"channel", id}, {"volume", -3.0}}), ContainsSubstring("no volume"));
	RenderChannel render;
	for (const RenderChannel& channel : engine.renderSnapshots().acquire().channels)
		if (channel.id == id)
			render = channel;
	CHECK(render.midiVolume == 90);
	CHECK(render.midiPan == 32);

	// The channel's strip sends each when it is new or changes, and both again when playback starts.
	auto state = std::make_shared<ChannelState>();
	state->automation.setAutomation(channelAutomation(render, 6.0));
	ChannelStrip strip(state, std::make_shared<MidiSequencer>());
	strip.prepareFor(48000.0, 64);
	const graph::EventBuffer in(graph::g_maxEventsPerBlock);
	graph::EventBuffer out(graph::g_maxEventsPerBlock);
	const graph::TransportSegment segment{0, 64, 0};
	const auto controllers = [&](const graph::TransportBlock& transport)
	{
		out.clear();
		strip.process({nullptr, 0, 64, in, out, transport});
		std::vector<std::pair<int, int>> sent;
		for (const graph::ProcessEvent& event : out)
			if (event.type == graph::ProcessEvent::Type::Controller && event.channel == 0)
				sent.emplace_back(event.key, midi::controllerToMidi1(event.value));
		return sent;
	};
	using Sent = std::vector<std::pair<int, int>>;
	const graph::TransportBlock stopped;
	CHECK(controllers(stopped) == Sent{{7, 90}, {10, 32}});
	CHECK(controllers(stopped).empty());
	// A new volume alone, so a part's own CC 10 stays.
	render.midiVolume = 100;
	state->automation.setAutomation(channelAutomation(render, 6.0));
	CHECK(controllers(stopped) == Sent{{7, 100}});
	CHECK(controllers({true, 0, &segment, 1}) == Sent{{7, 100}, {10, 32}});
	render.midiVolume.reset();
	render.midiPan.reset();
	state->automation.setAutomation(channelAutomation(render, 6.0));
	CHECK(controllers(stopped).empty());

	// Undo takes them back.
	run(client, "history.undo"); // the audio track
	run(client, "history.undo");
	CHECK(run(client, "project.get").at("channels")[0].at("midiVolume").is_null());
}
