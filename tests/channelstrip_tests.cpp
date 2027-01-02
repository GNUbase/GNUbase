// SPDX-License-Identifier: GPL-3.0-or-later
#include "engine/audio/automation.h"
#include "engine/audio/eqresponse.h"
#include "engine/audio/stripsections.h"
#include "engine/document/serialize.h"
#include "engine/document/stripparameters.h"
#include "engine/engine.h"
#include "engine/graph/events.h"
#include "testutils/heldjob.h"
#include "testutils/testutils.h"

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <catch2/matchers/catch_matchers_floating_point.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <memory>
#include <optional>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

// The channel strip's sections (#107, docs/features/channel-strip.md), measured with audio.analyze as an MCP client
// would.
using namespace gnubase::engine;
using Catch::Matchers::ContainsSubstring;
using Catch::Matchers::WithinAbs;

namespace
{
	constexpr int64_t g_block = 4800; // frames measured at a time, after twice as many that let changes settle

	Json run(Client& client, const std::string& command, Json parameters = Json::object())
	{
		const Result result = client.call(command, std::move(parameters));
		INFO(command << " failed: " << result.error);
		REQUIRE(result.ok());
		return result.value;
	}

	// A stereo audio track that monitors a sine on the device input, rendered offline.
	class Strip
	{
	public:
		explicit Strip(double frequency = 1000.0, double dbfs = -6.0, const std::string& direction = "")
		{
			channel = run(client, "track.add", {{"type", "audio"}}).at("channel").at("id").get<ObjectId>();
			run(client, "channel.set", {{"channel", channel}, {"monitor", true}});
			if (!direction.empty())
				for (const Json& bus : run(client, "project.get").at("busses").get<std::vector<Json>>())
					if (bus.at("direction") == direction)
						targetBus = bus.at("id").get<ObjectId>();
			run(client, "audio.setDevice",
				{{"sampleRate", 48000.0}, {"blockSize", 64}, {"captureSeconds", 60},
					{"input",
						{{"processor", "sine"},
							{"parameters", {{"Frequency", frequency}, {"Level", std::pow(10.0, dbfs / 20.0)}}}}}});
		}

		Json set(Json parameters)
		{
			if (targetBus != 0)
			{
				parameters["bus"] = targetBus;
				return run(client, "bus.set", parameters).at("bus");
			}
			parameters["channel"] = channel;
			return run(client, "channel.set", parameters).at("channel");
		}

		// Renders three blocks and measures the left output in the last, once the sections have glided.
		Json measure()
		{
			run(client, "audio.render", {{"frames", 3 * g_block}});
			const auto captured = run(client, "audio.analyze", {{"channels", {0}}}).at("frames").get<int64_t>();
			return run(client, "audio.analyze", {{"channels", {0}}, {"start", captured - g_block}, {"frames", g_block}})
				.at("channels")
				.at(0);
		}

		double peakDb()
		{
			const double peak = measure().at("peak").get<double>();
			return peak > 0.0 ? 20.0 * std::log10(peak) : -200.0;
		}

		// Renders frames and returns the left output's peak in dB from frame `from` to `to` of them.
		double renderPeakDb(int64_t frames, int64_t from, int64_t to)
		{
			const auto start = run(client, "audio.analyze", {{"channels", {0}}}).at("frames").get<int64_t>() + from;
			run(client, "audio.render", {{"frames", frames}});
			const double peak =
				run(client, "audio.analyze", {{"channels", {0}}, {"start", start}, {"frames", to - from}})
					.at("channels")
					.at(0)
					.at("peak")
					.get<double>();
			return peak > 0.0 ? 20.0 * std::log10(peak) : -200.0;
		}

		// The last frames rendered, of the left output.
		std::vector<float> lastFrames(int64_t frames)
		{
			const auto captured = run(client, "audio.analyze", {{"channels", {0}}}).at("frames").get<int64_t>();
			return run(client, "audio.capture", {{"channel", 0}, {"start", captured - frames}, {"frames", frames}})
				.at("samples")
				.get<std::vector<float>>();
		}

		Engine engine;
		Client client{engine};
		ObjectId channel = 0;
		ObjectId targetBus = 0;
	};
}

TEST_CASE("bus.set validates, undoes and persists input and output strip sections", "[integration]")
{
	for (const std::string direction : {"input", "output"})
	{
		INFO(direction);
		Strip strip(1000.0, -6.0, direction);
		const Json initial = run(strip.client, "project.get");
		const Json changed = strip.set({{"pre", {{"gain", 6.0}, {"phase", true}}},
			{"eq", {{"bands", {{{"band", 2}, {"on", true}, {"gain", -3.0}}}}}},
			{"strip", {{"compressor", {{"on", true}, {"ratio", 4.0}}}}}});
		CHECK(changed.at("pre").at("gain") == 6.0);
		CHECK(changed.at("pre").at("phase") == true);
		CHECK(changed.at("eq").at("bands")[1].at("gain") == -3.0);
		CHECK(changed.at("strip").at("compressor").at("ratio") == 4.0);
		const Json saved = run(strip.client, "project.get");
		for (const Json& parameters :
			{Json{{"pre", {{"gain", 30.0}}}}, Json{{"eq", {{"bands", {{{"band", 2}, {"type", "lowShelf"}}}}}}},
				Json{{"strip", {{"gate", {{"on", 1}}}}}}})
		{
			Json call = parameters;
			call["bus"] = strip.targetBus;
			CHECK(!strip.client.call("bus.set", call).ok());
			CHECK(run(strip.client, "project.get") == saved);
		}
		run(strip.client, "history.undo");
		CHECK(run(strip.client, "project.get") == initial);
		run(strip.client, "history.redo");
		CHECK(run(strip.client, "project.get") == saved);
		const gnubase::test::TempDir dir;
		const std::string file = (dir.path() / "bus-strip.dawproject").u8string();
		run(strip.client, "project.save", {{"path", file}});
		run(strip.client, "project.new");
		run(strip.client, "project.load", {{"path", file}});
		CHECK(run(strip.client, "project.get").at("busses") == saved.at("busses"));
		Json legacy = saved;
		for (Json& bus : legacy.at("busses"))
			for (const char* key : {"pre", "eq", "strip"})
				bus.erase(key);
		for (const Bus& bus : projectFromJson(legacy).busses)
		{
			CHECK(toJson(bus).at("pre").at("gain") == 0.0);
			CHECK(toJson(bus).at("strip").at("limiter").at("on") == false);
		}
	}
}

TEST_CASE("input and output bus sections process like a channel before the bus fader", "[integration]")
{
	for (const std::string direction : {"input", "output"})
	{
		INFO(direction);
		Strip bus(1379.0, -6.0, direction);
		Strip reference(1379.0);
		// Exercise each core, including changes while active and a return to bit-exact bypass.
		const std::vector<Json> settings = {{{"pre", {{"gain", 0.0}}}}, {{"pre", {{"gain", 6.0}, {"phase", true}}}},
			{{"pre", {{"gain", -3.0}, {"lowCut", {{"on", true}, {"frequency", 500.0}, {"slope", 24}}}}}},
			{{"pre", {{"highCut", {{"on", true}, {"frequency", 2000.0}, {"slope", 48}}}}}},
			{{"eq", {{"bands", {{{"band", 2}, {"on", true}, {"frequency", 1000.0}, {"gain", 12.0}}}}}}},
			{{"strip", {{"gate", {{"on", true}, {"threshold", 0.0}, {"range", -30.0}}}}}},
			{{"strip", {{"gate", {{"on", false}}}, {"compressor", {{"on", true}, {"threshold", -30.0}}}}}},
			{{"strip", {{"compressor", {{"on", false}}}, {"limiter", {{"on", true}, {"threshold", -20.0}}}}}},
			{{"pre", {{"gain", 0.0}, {"phase", false}, {"lowCut", {{"on", false}}}, {"highCut", {{"on", false}}}}},
				{"eq", {{"bypass", true}}}, {"strip", {{"limiter", {{"on", false}}}}}}};
		for (const Json& values : settings)
		{
			INFO(values.dump());
			bus.set(values);
			reference.set(values);
			CHECK_THAT(bus.peakDb(), WithinAbs(reference.peakDb(), 0.001));
			const std::vector<float> actual = bus.lastFrames(g_block);
			const std::vector<float> expected = reference.lastFrames(g_block);
			REQUIRE(actual.size() == expected.size());
			double difference = 0.0;
			for (size_t i = 0; i < actual.size(); ++i)
				difference = std::max(difference, static_cast<double>(std::abs(actual[i] - expected[i])));
			CHECK(difference < 0.00001);
		}
		CHECK(bus.lastFrames(g_block) == reference.lastFrames(g_block));
		bus.set({{"volume", -6.0}});
		CHECK_THAT(bus.peakDb(), WithinAbs(-12.0, 0.05));
	}
}

TEST_CASE("channel.set changes the strip's sections, checks them, undoes them and saves them", "[integration]")
{
	Strip strip;
	const Json initial = run(strip.client, "project.get").at("channels")[0];
	CHECK(initial.at("pre") ==
		Json({{"gain", 0.0}, {"phase", false}, {"lowCut", {{"on", false}, {"frequency", 20.0}, {"slope", 12}}},
			{"highCut", {{"on", false}, {"frequency", 20000.0}, {"slope", 12}}}}));
	CHECK(initial.at("eq").at("bands").size() == 4);
	CHECK(initial.at("eq").at("bands")[1] ==
		Json({{"band", 2}, {"on", false}, {"type", "bell"}, {"frequency", 500.0}, {"gain", 0.0}, {"q", 1.0}}));
	CHECK(initial.at("strip").at("compressor").at("on") == false);

	// Each object changes only what it has.
	const Json changed = strip.set({{"pre", {{"gain", 6.0}, {"lowCut", {{"on", true}, {"slope", 24}}}}},
		{"eq", {{"bands", {{{"band", 4}, {"type", "highCut"}, {"on", true}}}}}},
		{"strip", {{"limiter", {{"on", true}, {"threshold", -3.0}}}}}});
	CHECK(changed.at("pre").at("gain") == 6.0);
	CHECK(changed.at("pre").at("phase") == false);
	CHECK(changed.at("pre").at("lowCut") == Json({{"on", true}, {"frequency", 20.0}, {"slope", 24}}));
	CHECK(changed.at("eq").at("bands")[3].at("type") == "highCut");
	CHECK(changed.at("eq").at("bands")[3].at("frequency") == 8000.0);
	CHECK(changed.at("strip").at("limiter") ==
		Json({{"on", true}, {"type", "brickwall"}, {"threshold", -3.0}, {"release", 50.0}, {"autoRelease", false}}));
	const Json before = run(strip.client, "project.get");

	const auto refused = [&strip](Json parameters, const std::string& reason)
	{
		parameters["channel"] = strip.channel;
		const Result result = strip.client.call("channel.set", parameters);
		INFO(parameters.dump());
		CHECK_THAT(result.error, ContainsSubstring(reason));
	};
	// The schema refuses fields of the wrong type or out of range (#636), so MCP clients can check their calls.
	refused({{"pre", {{"gain", 30.0}}}}, "pre.gain must be at most 24");
	refused({{"pre", {{"highCut", {{"frequency", 30.0}}}}}}, "pre.highCut.frequency must be at least 50");
	refused({{"pre", {{"lowCut", {{"slope", 18}}}}}}, "slope must be one of [6,12,24,36,48]");
	refused({{"pre", {{"lowcut", {{"on", true}}}}}}, "lowcut");
	refused({{"eq", {{"bands", {{{"band", 2}, {"type", "lowShelf"}}}}}}}, "eq band 2 can't be of type");
	refused({{"eq", {{"bands", {{{"band", 5}}}}}}}, "band must be at most 4");
	refused({{"eq", {{"bands", {{{"on", true}}}}}}}, "band");
	refused({{"strip", {{"compressor", {{"ratio", 0.5}}}}}}, "strip.compressor.ratio must be at least 1");
	refused({{"strip", {{"gate", {{"on", 1}}}}}}, "strip.gate.on must be boolean");
	refused({{"strip", {{"limiter", {{"release", 2000.0}}}}}}, "strip.limiter.release must be at most 1000");
	const Json midi = run(strip.client, "track.add", {{"type", "midi"}}).at("channel");
	CHECK_THAT(strip.client.call("channel.set", {{"channel", midi.at("id")}, {"eq", Json::object()}}).error,
		ContainsSubstring("a MIDI channel has no pre, eq or strip section"));
	run(strip.client, "history.undo"); // the MIDI track
	CHECK(run(strip.client, "project.get") == before);

	run(strip.client, "history.undo");
	CHECK(run(strip.client, "project.get").at("channels")[0] == initial);
	run(strip.client, "history.redo");
	CHECK(run(strip.client, "project.get") == before);

	const gnubase::test::TempDir dir;
	const std::string file = (dir.path() / "strip.dawproject").u8string();
	run(strip.client, "project.save", {{"path", file}});
	run(strip.client, "project.new");
	run(strip.client, "project.load", {{"path", file}});
	CHECK(run(strip.client, "project.get").at("channels")[0] == before.at("channels")[0]);
}

TEST_CASE("a strip with every section off passes its audio unchanged", "[integration]")
{
	Strip strip;
	Strip reference;
	strip.set({{"pre", {{"gain", 0.0}}}});
	run(strip.client, "audio.render", {{"frames", 3 * g_block}});
	run(reference.client, "audio.render", {{"frames", 3 * g_block}});
	CHECK(strip.lastFrames(g_block) == reference.lastFrames(g_block));
	// Sections that were on and went off again pass it unchanged too, once they have glided out.
	strip.set({{"eq", {{"bands", {{{"band", 2}, {"on", true}, {"gain", 6.0}}}}}}});
	run(strip.client, "audio.render", {{"frames", g_block}});
	strip.set({{"eq", {{"bands", {{{"band", 2}, {"on", false}}}}}}});
	run(strip.client, "audio.render", {{"frames", 3 * g_block}});
	run(reference.client, "audio.render", {{"frames", 4 * g_block}});
	CHECK(strip.lastFrames(g_block) == reference.lastFrames(g_block));
}

TEST_CASE("the pre section's gain, phase and cut filters change the output", "[integration]")
{
	Strip strip(1000.0, -6.0);
	CHECK_THAT(strip.peakDb(), WithinAbs(-6.0, 0.05));
	strip.set({{"pre", {{"gain", 6.0}}}});
	CHECK_THAT(strip.peakDb(), WithinAbs(0.0, 0.05));
	strip.set({{"pre", {{"gain", -12.0}}}});
	CHECK_THAT(strip.peakDb(), WithinAbs(-18.0, 0.05));

	// The phase inverts the polarity: the output is the negated input.
	Strip reference(1000.0, -6.0);
	strip.set({{"pre", {{"gain", 0.0}, {"phase", true}}}});
	run(strip.client, "audio.render", {{"frames", 6 * g_block}});      // the gain glides to exactly -1
	run(reference.client, "audio.render", {{"frames", 15 * g_block}}); // as many as the strip got
	const std::vector<float> inverted = strip.lastFrames(g_block);
	const std::vector<float> original = reference.lastFrames(g_block);
	REQUIRE(inverted.size() == original.size());
	size_t wrong = 0;
	for (size_t i = 0; i < inverted.size(); ++i)
		wrong += inverted[i] == -original[i] ? 0 : 1;
	CHECK(wrong == 0);
	strip.set({{"pre", {{"phase", false}}}});

	// A 48 dB low cut at 8 kHz takes a 1 kHz sine down by about 144 dB, a 12 dB one by about 36 dB (38 with the
	// frequency warping of the digital filter this close to half the sample rate); a high cut at 125 Hz by about
	// 36 dB at 12 dB per octave.
	strip.set({{"pre", {{"lowCut", {{"on", true}, {"frequency", 8000.0}, {"slope", 48}}}}}});
	CHECK(strip.peakDb() < -100.0);
	strip.set({{"pre", {{"lowCut", {{"slope", 12}}}}}});
	CHECK_THAT(strip.peakDb(), WithinAbs(-6.0 - 38.0, 1.0));
	strip.set({{"pre", {{"lowCut", {{"on", false}}}, {"highCut", {{"on", true}, {"frequency", 125.0}}}}}});
	CHECK_THAT(strip.peakDb(), WithinAbs(-6.0 - 36.0, 1.0));
	strip.set({{"pre", {{"highCut", {{"on", false}}}}}});
	CHECK_THAT(strip.peakDb(), WithinAbs(-6.0, 0.05));
}

TEST_CASE("the equalizer's bands boost and cut, and its bypass turns them off", "[integration]")
{
	Strip strip(1000.0, -12.0);
	// A bell at the sine's frequency changes it by its gain.
	strip.set({{"eq", {{"bands", {{{"band", 3}, {"on", true}, {"frequency", 1000.0}, {"gain", 9.0}}}}}}});
	CHECK_THAT(strip.peakDb(), WithinAbs(-3.0, 0.1));
	strip.set({{"eq", {{"bands", {{{"band", 2}, {"on", true}, {"frequency", 1000.0}, {"gain", -15.0}}}}}}});
	CHECK_THAT(strip.peakDb(), WithinAbs(-18.0, 0.1));
	strip.set({{"eq", {{"bypass", true}}}});
	CHECK_THAT(strip.peakDb(), WithinAbs(-12.0, 0.05));
	strip.set({{"eq", {{"bypass", false}, {"bands", {{{"band", 2}, {"on", false}}, {{"band", 3}, {"on", false}}}}}}});

	// A low shelf far above the sine lifts it by its gain; band 4 as a high cut far below it takes it down.
	strip.set({{"eq", {{"bands", {{{"band", 1}, {"on", true}, {"frequency", 16000.0}, {"gain", 6.0}}}}}}});
	CHECK_THAT(strip.peakDb(), WithinAbs(-6.0, 0.2));
	strip.set({{"eq",
		{{"bands",
			{{{"band", 1}, {"on", false}}, {{"band", 4}, {"on", true}, {"type", "highCut"}, {"frequency", 62.5}}}}}}});
	CHECK_THAT(strip.peakDb(), WithinAbs(-12.0 - 48.0, 1.5)); // 4 octaves at 12 dB per octave
}

TEST_CASE("an equalizer band or cut filter turned on from all-off glides in", "[integration]")
{
	Strip strip(1000.0, -12.0);
	run(strip.client, "audio.render", {{"frames", g_block}});
	// A 1 kHz sine has its peak in every 48 frames: in the first millisecond after the change, 1/20 of the glide, the
	// level has barely moved.
	const auto glidesIn = [&strip](const Json& on, double target)
	{
		INFO(on.dump());
		strip.set(on);
		CHECK_THAT(strip.renderPeakDb(g_block, 0, 48), WithinAbs(-12.0, 1.0));
		CHECK_THAT(strip.peakDb(), WithinAbs(target, 1.0));
	};
	const Json bell = {{"eq", {{"bands", {{{"band", 3}, {"on", true}, {"frequency", 1000.0}, {"gain", 12.0}}}}}}};
	const Json bellOff = {{"eq", {{"bands", {{{"band", 3}, {"on", false}}}}}}};
	const Json cut = {{"pre", {{"lowCut", {{"on", true}, {"frequency", 2000.0}, {"slope", 12}}}}}};
	const Json cutOff = {{"pre", {{"lowCut", {{"on", false}}}}}};
	// Each equalizer the first time, the second once the cut has glided out but goes on running for its tail.
	glidesIn(cut, -12.0 - 12.0); // an octave at 12 dB per octave
	strip.set(cutOff);
	run(strip.client, "audio.render", {{"frames", g_block / 2}});
	glidesIn(bell, 0.0);
	strip.set(bellOff);
	// After an idle spell, longer than the filters' tail, too.
	run(strip.client, "audio.render", {{"frames", 3 * g_block}});
	glidesIn(cut, -12.0 - 12.0);
	strip.set(cutOff);
	run(strip.client, "audio.render", {{"frames", 3 * g_block}});
	glidesIn(bell, 0.0);
}

TEST_CASE("the EQ/Filter Transition setting makes a strip's EQ change at once in Quick", "[integration]")
{
	Strip strip(1000.0, -12.0);
	strip.set({{"eq", {{"bands", {{{"band", 3}, {"on", true}, {"frequency", 1000.0}, {"gain", -12.0}}}}}}});
	run(strip.client, "audio.render", {{"frames", g_block}});
	CHECK_THAT(strip.peakDb(), WithinAbs(-24.0, 0.5));
	// Soft, the default: the gain glides there, so 1 ms into the change the level has barely moved.
	strip.set({{"eq", {{"bands", {{{"band", 3}, {"gain", 12.0}}}}}}});
	CHECK_THAT(strip.renderPeakDb(g_block, 0, 48), WithinAbs(-24.0, 1.0));
	CHECK_THAT(strip.peakDb(), WithinAbs(0.0, 0.5));
	// Quick: the change is there in the first millisecond.
	run(strip.client, "settings.set", {{"key", "audio.eqTransition"}, {"value", "quick"}});
	strip.set({{"eq", {{"bands", {{{"band", 3}, {"gain", -12.0}}}}}}});
	run(strip.client, "audio.render", {{"frames", g_block}});
	CHECK_THAT(strip.peakDb(), WithinAbs(-24.0, 0.5));
	strip.set({{"eq", {{"bands", {{{"band", 3}, {"gain", 12.0}}}}}}});
	CHECK_THAT(strip.renderPeakDb(g_block, 0, 48), WithinAbs(0.0, 3.0));
}

TEST_CASE("an equalizer band or cut filter that comes on comes in at its settings", "[integration]")
{
	Strip strip(1000.0, -12.0);
	run(strip.client, "audio.render", {{"frames", g_block}});
	// 25 to 30 ms after it comes on, past its 20 ms glide in, a band is where it settles, rather than still sweeping
	// there from its old frequency.
	const auto comesIn = [&strip](const Json& on)
	{
		INFO(on.dump());
		strip.set(on);
		const double early = strip.renderPeakDb(g_block, 1200, 1440);
		CHECK_THAT(early, WithinAbs(strip.peakDb(), 1.0));
	};
	// Turned on with a frequency far from its 20 Hz default, in the same call.
	comesIn({{"pre", {{"lowCut", {{"on", true}, {"frequency", 2000.0}}}}}});
	CHECK_THAT(strip.peakDb(), WithinAbs(-12.0 - 12.0, 1.0)); // an octave at 12 dB per octave
	// A frequency changed while the band is off and its equalizer idle, longer than the filters' tail.
	strip.set({{"pre", {{"lowCut", {{"on", false}}}}}});
	run(strip.client, "audio.render", {{"frames", 3 * g_block}});
	strip.set({{"pre", {{"lowCut", {{"frequency", 4000.0}}}}}});
	run(strip.client, "audio.render", {{"frames", g_block}});
	comesIn({{"pre", {{"lowCut", {{"on", true}}}}}});
	CHECK_THAT(strip.peakDb(), WithinAbs(-12.0 - 24.0, 1.5));
	// An equalizer band, turned on with a new frequency and Q.
	comesIn({{"eq", {{"bands", {{{"band", 3}, {"on", true}, {"frequency", 1000.0}, {"gain", 12.0}, {"q", 4.0}}}}}}});
}

TEST_CASE("the equalizer's Q sets a bell's width, and band 1 can be a low cut", "[integration]")
{
	Strip strip(1000.0, -12.0);
	// A bell an octave above the sine lifts it more when it is wide than when it is narrow.
	strip.set({{"eq", {{"bands", {{{"band", 3}, {"on", true}, {"frequency", 2000.0}, {"gain", 12.0}, {"q", 0.5}}}}}}});
	const double wide = strip.peakDb();
	strip.set({{"eq", {{"bands", {{{"band", 3}, {"q", 8.0}}}}}}});
	const double narrow = strip.peakDb();
	CHECK(wide > -12.0 + 6.0);
	CHECK(narrow < -12.0 + 1.0);
	strip.set({{"eq", {{"bands", {{{"band", 3}, {"on", false}}}}}}});

	// Band 1 as a low cut far above the sine takes it down, at 12 dB per octave.
	strip.set({{"eq", {{"bands", {{{"band", 1}, {"on", true}, {"type", "lowCut"}, {"frequency", 8000.0}}}}}}});
	CHECK(strip.peakDb() < -12.0 - 30.0);
}

TEST_CASE("the strip's dynamics follow their attack and release times", "[integration]")
{
	// The pre gain, before the dynamics, steps the level, gliding with a time constant of 20 ms. Returns the peak 20
	// to 40 ms after a step up, which crosses the threshold at once, or 80 to 100 ms after a step down, which crosses
	// it later, with the time at `fast` and at `slow`.
	const auto compare =
		[](const char* section, const char* time, double fast, double slow, Json settings, double from, double to)
	{
		settings["on"] = true;
		const int64_t start = to > from ? 960 : 3840;
		const auto afterStep = [&](double value)
		{
			settings[time] = value;
			Strip strip(1000.0, -6.0);
			strip.set({{"pre", {{"gain", from}}}, {"strip", {{section, settings}}}});
			strip.peakDb();
			strip.set({{"pre", {{"gain", to}}}});
			return strip.renderPeakDb(g_block, start, start + 960);
		};
		return std::make_pair(afterStep(fast), afterStep(slow));
	};

	// The gate opens over its attack and closes over its release.
	const Json gate = {{"threshold", -20.0}, {"range", -60.0}};
	auto [quick, late] = compare("gate", "attack", 0.01, 100.0, gate, -24.0, 0.0);
	CHECK(quick > late + 6.0);
	std::tie(quick, late) = compare("gate", "release", 1.0, 4000.0, gate, 0.0, -24.0);
	CHECK(quick < late - 6.0);

	// The compressor takes the level down over its attack and lets it up over its release.
	const Json compressor = {{"threshold", -24.0}, {"ratio", 8.0}};
	std::tie(quick, late) = compare("compressor", "attack", 0.1, 100.0, compressor, -24.0, 0.0);
	CHECK(quick < late - 6.0);
	std::tie(quick, late) = compare("compressor", "release", 10.0, 2000.0, compressor, 0.0, -24.0);
	CHECK(quick > late + 6.0);

	// The limiter lets the level up over its release; it has no attack, it looks ahead.
	std::tie(quick, late) = compare("limiter", "release", 1.0, 1000.0, {{"threshold", -20.0}}, 12.0, -20.0);
	CHECK(quick > late + 6.0);
}

TEST_CASE("the strip's gate, compressor and limiter shape the dynamics", "[integration]")
{
	Strip strip(1000.0, -6.0);
	// The gate closes below its threshold, down to its range, and lets louder signals through.
	strip.set({{"strip", {{"gate", {{"on", true}, {"threshold", -3.0}, {"range", -40.0}}}}}});
	CHECK_THAT(strip.peakDb(), WithinAbs(-46.0, 0.5));
	strip.set({{"strip", {{"gate", {{"threshold", -20.0}}}}}});
	CHECK_THAT(strip.peakDb(), WithinAbs(-6.0, 0.05));
	strip.set({{"strip", {{"gate", {{"on", false}}}}}});

	// The compressor lowers what is above its threshold by its ratio, and its makeup raises the result.
	strip.set({{"strip", {{"compressor", {{"on", true}, {"threshold", -30.0}, {"ratio", 4.0}}}}}});
	const double compressed = strip.peakDb();
	CHECK(compressed < -20.0);
	CHECK(compressed > -26.0); // a sine's level wobbles through the attack and release
	strip.set({{"strip", {{"compressor", {{"makeup", 10.0}}}}}});
	CHECK_THAT(strip.peakDb(), WithinAbs(compressed + 10.0, 0.1));
	strip.set({{"strip", {{"compressor", {{"on", false}}}}}});
	CHECK_THAT(strip.peakDb(), WithinAbs(-6.0, 0.05));

	// No sample leaves the limiter above its threshold; it comes after the pre gain.
	strip.set({{"pre", {{"gain", 12.0}}}, {"strip", {{"limiter", {{"on", true}, {"threshold", -10.0}}}}}});
	CHECK_THAT(strip.peakDb(), WithinAbs(-10.0, 0.05));
	strip.set({{"strip", {{"limiter", {{"on", false}}}}}});
	CHECK_THAT(strip.peakDb(), WithinAbs(6.0, 0.05));
}

TEST_CASE("the strip's gate and compressor fade in and out when they switch on and off", "[integration]")
{
	// The sine is at -6 dB. Its peak over the first 1.5 ms after a switch stays on the side of where the level was,
	// halfway in amplitude, through the switch's 5 ms crossfade, and from 10 ms on it is there.
	const auto check = [](const char* section, const Json& settings)
	{
		Strip strip(1000.0, -6.0);
		Json on = settings;
		on["on"] = true;
		strip.set({{"strip", {{section, on}}}});
		const double level = strip.peakDb();
		CHECK(level < -15.0);
		const double halfway = 20.0 * std::log10((std::pow(10.0, level / 20.0) + std::pow(10.0, -6.0 / 20.0)) / 2.0);
		strip.set({{"strip", {{section, {{"on", false}}}}}});
		CHECK(strip.renderPeakDb(g_block, 0, 72) < halfway);
		CHECK_THAT(strip.renderPeakDb(g_block, 480, g_block), WithinAbs(-6.0, 0.05));
		strip.set({{"strip", {{section, {{"on", true}}}}}});
		CHECK(strip.renderPeakDb(g_block, 0, 72) > halfway);
		CHECK_THAT(strip.renderPeakDb(g_block, 480, g_block), WithinAbs(level, 1.0));
	};
	// A gate that stays closed, and a compressor that takes more than 9 dB off.
	check("gate", {{"threshold", -3.0}, {"range", -40.0}});
	check("compressor", {{"threshold", -30.0}, {"ratio", 4.0}, {"attack", 0.1}});
}

TEST_CASE("the pre section runs before the plugin slots, the equalizer and the dynamics after them", "[integration]")
{
	Strip strip(1000.0, -6.0);
	const Json slot = run(strip.client, "plugin.insert", {{"channel", strip.channel}, {"plugin", "builtin:limiter"}})
						  .at("slot")
						  .at("id");
	gnubase::test::waitForPlugin(strip.client, slot);
	constexpr uint32_t ceiling = 1; // the limiter plugin's ceiling in dB
	run(strip.client, "parameter.set",
		{{"channel", strip.channel}, {"target", {{"type", "plugin"}, {"slot", slot}, {"parameter", ceiling}}},
			{"value", -20.0}});
	CHECK_THAT(strip.peakDb(), WithinAbs(-20.0, 0.1));

	// The pre gain drives the plugin, which still stops it at -20 dB; the EQ lifts what comes out of it.
	strip.set({{"pre", {{"gain", 12.0}}}});
	CHECK_THAT(strip.peakDb(), WithinAbs(-20.0, 0.1));
	strip.set({{"eq", {{"bands", {{{"band", 3}, {"on", true}, {"frequency", 1000.0}, {"gain", 12.0}}}}}}});
	CHECK_THAT(strip.peakDb(), WithinAbs(-8.0, 0.2));
}

TEST_CASE("the strip's limiter adds its look-ahead to the channel's latency while it is on", "[unit]")
{
	// limiter: on, or its automation plays (#658).
	const auto latency = [](StripPart part, bool limiter)
	{
		ChannelStrip strip(std::make_shared<ChannelState>(), nullptr, {}, std::nullopt, false, part, limiter);
		strip.prepareFor(48000.0, 64);
		return strip.latency();
	};
	CHECK(latency(StripPart::Whole, false) == 0);
	CHECK(latency(StripPart::Whole, true) == 48); // 1 ms at 48 kHz
	CHECK(latency(StripPart::Fader, true) == 48);
	CHECK(latency(StripPart::Source, true) == 0); // the limiter comes after the plugin slots
}

TEST_CASE("a bus limiter reports and applies its look-ahead only while enabled", "[unit]")
{
	for (const double sampleRate : {48000.0, 96000.0})
	{
		const auto state = std::make_shared<ChannelState>();
		for (const bool enabled : {false, true, false})
		{
			RenderBus bus;
			bus.sections.limiter.on = enabled;
			bus.sections.limiter.threshold = -20.0;
			state->automation.setAutomation(busAutomation(bus, 0.0));
			BusStrip strip(state, enabled);
			strip.prepareFor(sampleRate, 256);
			const auto latency = enabled ? static_cast<uint32_t>(sampleRate / 1000.0) : 0;
			CHECK(strip.latency() == latency);
			std::vector<float> audio(256, 0.5F);
			float* const channels[] = {audio.data()};
			graph::EventBuffer events;
			const graph::TransportBlock transport;
			strip.process({channels, 1, 256, events, events, transport});
			for (size_t i = 0; i < audio.size(); ++i)
			{
				if (!enabled)
					CHECK(audio[i] == 0.5F);
				else if (i < latency)
					CHECK(audio[i] == 0.0F);
				else
					CHECK(std::abs(audio[i]) <= 0.1F);
			}
		}
	}
}

TEST_CASE("a bus takes its volume at once in its first block, and later volumes glide (#2950)", "[unit]")
{
	const auto state = std::make_shared<ChannelState>();
	const bool playing = GENERATE(false, true);
	// Each strip is the bus's processor in a graph of its own; the state is what the graphs share.
	const auto play = [&state](double volume, bool rolling)
	{
		RenderBus bus;
		bus.volume = volume;
		std::unique_ptr<ChannelAutomation> automation = busAutomation(bus, 6.0);
		for (PlayedLane& lane : automation->lanes)
			for (const PlayedLane& old : state->automation.latest().lanes)
				lane.smooth = lane.smooth ||
					(lane.glides() && lane.target == old.target && lane.points.empty() && old.points.empty() &&
						lane.staticValue != old.staticValue);
		state->automation.setAutomation(std::move(automation));
		BusStrip strip(state, false);
		strip.prepareFor(48000.0, 512);
		std::vector<float> audio(512, 1.0F);
		float* const channels[] = {audio.data()};
		graph::EventBuffer events;
		const graph::TransportSegment segment{0, 512, 0};
		const graph::TransportBlock transport{rolling, 0, rolling ? &segment : nullptr, rolling ? 1U : 0U};
		strip.process({channels, 1, 512, events, events, transport});
		return audio;
	};
	const auto gain = [](double volume) { return static_cast<float>(volumeGain(volume)); };
	const std::vector<float> first = play(-12.0, playing);
	CHECK(first.front() == gain(-12.0));
	CHECK(std::count(first.begin(), first.end(), gain(-12.0)) == 512);
	const std::vector<float> changed = play(6.0, true); // over 5 ms, 240 frames
	CHECK(changed.front() < 0.3F);
	CHECK(changed[120] > changed.front());
	CHECK(changed[120] < gain(6.0));
	CHECK(changed.back() == gain(6.0));
}

TEST_CASE("the strip's limiter delays only while its look-ahead counts in the channel's latency", "[unit]")
{
	// However its value reads, the limiter runs only while the graph reports its look-ahead: a channel.set that turns
	// it on reaches the old strip, which reports none, before the program with the new strips arrives (#878).
	constexpr uint32_t frames = 64;
	constexpr size_t lookAhead = 48; // 1 ms at 48 kHz
	constexpr float ceiling = 0.1F;  // the threshold of -20 dB
	const std::vector<float> input(frames, 0.5F);
	const auto render = [&input](bool on, bool counts)
	{
		StripSections sections;
		sections.prepare(48000.0, frames);
		graph::EventBuffer events(4);
		const auto value = [&events](uint32_t parameter, double newValue)
		{
			graph::ProcessEvent event;
			event.type = graph::ProcessEvent::Type::Parameter;
			event.parameter = g_stripEvents + parameter;
			event.parameterValue = newValue;
			events.add(event);
		};
		value(StripParameter::LimiterThreshold, -20.0);
		value(StripParameter::LimiterOn, on ? 1.0 : 0.0);
		std::vector<float> audio = input;
		float* const channels[1] = {audio.data()};
		sections.processPost(events, counts, g_stripOrder, channels, 1, frames);
		CHECK(sections.latency(counts) == (counts ? lookAhead : 0));
		return audio;
	};

	// Without the look-ahead counted it doesn't run at all, on or off: nothing is delayed and nothing is limited.
	CHECK(render(true, false) == input);
	CHECK(render(false, false) == input);

	// With it, it delays by the look-ahead whether it limits or not, and while it limits no sample leaves above the
	// threshold.
	const std::vector<float> bypassed = render(false, true);
	REQUIRE(bypassed.size() == frames);
	for (size_t i = 0; i < frames; ++i)
		CHECK(bypassed[i] == (i < lookAhead ? 0.0F : input[i - lookAhead]));
	const std::vector<float> limited = render(true, true);
	REQUIRE(limited.size() == frames);
	for (size_t i = 0; i < frames; ++i)
		if (i < lookAhead)
			CHECK(limited[i] == 0.0F);
		else
			CHECK(limited[i] <= ceiling); // no sample leaves above the threshold
	CHECK_THAT(limited.back(), WithinAbs(ceiling, 1e-6));
}

TEST_CASE("the equalizer's computed response is what the engine does to the sound", "[integration]")
{
	// Every kind of band, both cuts, and what a bypass leaves of them.
	const Json settings = GENERATE(Json::parse(R"({"eq": {"bands": [{"band": 1, "on": true, "gain": 6.0},
			{"band": 2, "on": true, "frequency": 700.0, "gain": -9.0, "q": 2.0},
			{"band": 3, "on": true, "frequency": 3000.0, "gain": 12.0, "q": 0.5}, {"band": 4, "on": true, "gain": -5.0}]},
			"pre": {"gain": 0.0}})"),
		Json::parse(R"({"eq": {"bands": [{"band": 1, "on": true, "type": "lowCut", "frequency": 200.0},
			{"band": 4, "on": true, "type": "highCut", "frequency": 6000.0}]},
			"pre": {"lowCut": {"on": true, "frequency": 60.0, "slope": 24},
				"highCut": {"on": true, "frequency": 9000.0, "slope": 6}}})"),
		Json::parse(R"({"eq": {"bypass": true, "bands": [{"band": 2, "on": true, "gain": 20.0}]},
			"pre": {"lowCut": {"on": true, "frequency": 500.0, "slope": 24}}})"));
	const std::vector<double> frequencies = {50.0, 200.0, 700.0, 2000.0, 8000.0, 14000.0};
	const std::vector<double> computed = eqResponse(sectionsFromJson(settings), 48000.0, frequencies);
	REQUIRE(computed.size() == frequencies.size());
	for (size_t i = 0; i < frequencies.size(); ++i)
	{
		INFO(settings.dump() << " at " << frequencies[i] << " Hz");
		Strip strip(frequencies[i], -30.0);
		const double before = strip.measure().at("rmsDb").get<double>();
		strip.set(settings);
		CHECK_THAT(strip.measure().at("rmsDb").get<double>() - before, WithinAbs(computed[i], 0.05));
	}
}

TEST_CASE("meter.get tells by how much the strip's gate, compressor and limiter reduce the level", "[integration]")
{
	const std::string direction = GENERATE("", "output"); // a channel's strip and an output bus's
	Strip strip(1000.0, -6.0, direction);
	const auto reductions = [&strip]
	{
		strip.measure();
		const Json channels =
			run(strip.client, "meter.get", {{"channels", {strip.targetBus != 0 ? strip.targetBus : strip.channel}}})
				.at("channels");
		REQUIRE(channels.size() == 1);
		return channels[0].at("gainReduction");
	};
	CHECK(reductions() ==
		Json{{"gate", nullptr}, {"compressor", nullptr}, {"limiter", nullptr}, {"tools", nullptr},
			{"saturation", nullptr}});

	// Below the compressor's threshold and the limiter's, and above the gate's, they pass the signal on.
	strip.set({{"strip",
		{{"gate", {{"on", true}, {"threshold", -20.0}, {"range", -40.0}}},
			{"compressor", {{"on", true}, {"threshold", 0.0}, {"ratio", 4.0}}},
			{"limiter", {{"on", true}, {"threshold", -3.0}}}}}});
	Json now = reductions();
	CHECK_THAT(now.at("gate").get<double>(), WithinAbs(0.0, 0.01));
	CHECK(now.at("compressor") == 0.0);
	CHECK_THAT(now.at("limiter").get<double>(), WithinAbs(0.0, 0.01));

	// 14 dB over the compressor's threshold at 4:1 are 10.5 dB less, which the makeup gain doesn't count in.
	strip.set({{"strip", {{"compressor", {{"threshold", -20.0}, {"attack", 0.1}, {"makeup", 6.0}}}}}});
	CHECK_THAT(reductions().at("compressor").get<double>(), WithinAbs(10.5, 0.2));
	// Nothing opens the gate: it closes to its range, and what comes after it has nothing to reduce.
	strip.set({{"strip", {{"gate", {{"threshold", -3.0}, {"release", 10.0}}}, {"compressor", {{"release", 10.0}}}}}});
	now = reductions();
	CHECK_THAT(now.at("gate").get<double>(), WithinAbs(40.0, 0.1));
	CHECK_THAT(now.at("compressor").get<double>(), WithinAbs(0.0, 0.01));
	// The limiter takes the 14 dB over its threshold.
	strip.set(
		{{"strip", {{"gate", {{"on", false}}}, {"compressor", {{"on", false}}}, {"limiter", {{"threshold", -20.0}}}}}});
	now = reductions();
	CHECK_THAT(now.at("limiter").get<double>(), WithinAbs(14.0, 0.05));
	CHECK(now.at("gate").is_null());
	CHECK(now.at("compressor").is_null());
}

TEST_CASE("the decoder adds the head-locked signal of its side-chain input to its output, unturned", "[unit]")
{
	// The fader decodes an Ambisonics channel into its destination and adds the decoder's side-chain input to what the
	// decode gives (reference manual pp. 861, 865, #190): the head-locked signal comes in at the decoder's own port
	// (g_decoderSideChainInput), so the strip hands its fader the block's side-chain buses.
	constexpr uint32_t frames = 64;
	const auto render = [](double headLock)
	{
		RenderChannel channel;
		channel.format = ChannelFormat::Ambisonics1;
		channel.panner = Panner::Decoder;
		channel.panned = ChannelFormat::Surround51;
		channel.sections.surround.decoderHeadLock = headLock;
		const auto state = std::make_shared<ChannelState>();
		state->automation.setAutomation(channelAutomation(channel, 6.0));
		const auto decodeGains = std::make_shared<const std::vector<float>>(
			conversionGains(ChannelFormat::Ambisonics1, ChannelFormat::Surround51, 1.0));
		const Panning panning{Panner::Decoder, StereoPanner::Balance, false, PanLaw::Minus3, ChannelFormat::Surround51,
			decodeGains, {}, {}, nullptr, SpeakerStates{}, false, static_cast<int>(g_decoderSideChainInput), {}, {},
			{}};
		ChannelStrip strip(state, nullptr, panning, std::nullopt, false, StripPart::Whole, false);
		strip.prepareFor(48000.0, frames);
		std::array<std::array<float, frames>, 6> audio{};
		float* const channels[] = {
			audio[0].data(), audio[1].data(), audio[2].data(), audio[3].data(), audio[4].data(), audio[5].data()};
		// The head-locked signal alone: a mono source in the middle of the decoder's 5.1 destination is on C.
		std::array<std::array<float, frames>, 6> locked{};
		std::fill(locked[2].begin(), locked[2].end(), 0.5F);
		float* const headLocked[] = {
			locked[0].data(), locked[1].data(), locked[2].data(), locked[3].data(), locked[4].data(), locked[5].data()};
		std::vector<graph::AudioBus> sideChains(static_cast<size_t>(g_decoderSideChainInput) + 1);
		sideChains[g_decoderSideChainInput] = {headLocked, 6};
		const graph::EventBuffer events(graph::g_maxEventsPerBlock);
		graph::EventBuffer played(graph::g_maxEventsPerBlock);
		const graph::TransportBlock transport;
		// Eight blocks let the fader's ramps arrive at the settings, as the first ones of a graph glide from nothing.
		for (int block = 0; block < 8; ++block)
			strip.process({channels, 4, frames, events, played, transport, sideChains.data(),
				static_cast<int>(sideChains.size())});
		return audio;
	};
	// At the Head-Lock gain of 100% the signal is there as it came, and on C alone: the decode adds nothing, since the
	// input is silent, and no turn moves the head-locked signal.
	const auto full = render(100.0);
	CHECK_THAT(full[2][0], WithinAbs(0.5, 1e-6));
	CHECK_THAT(full[2][frames - 1], WithinAbs(0.5, 1e-6));
	for (const size_t c : {0, 1, 3, 4, 5})
	{
		INFO("channel " << c);
		CHECK(full[c][0] == 0.0F);
	}
	// The gain scales it, and at 0% it is gone.
	CHECK_THAT(render(50.0)[2][0], WithinAbs(0.25, 1e-6));
	CHECK(render(0.0)[2][0] == 0.0F);
}
