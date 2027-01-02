// SPDX-License-Identifier: GPL-3.0-or-later
// Sends to group and effect channels, and routing that never closes a loop (#108, docs/features/routing.md).
#include "engine/document/document.h"
#include "engine/document/serialize.h"
#include "engine/document/stripparameters.h"
#include "engine/engine.h"
#include "testutils/heldjob.h"
#include "testutils/testutils.h"
#include "testutils/ticks.h"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <functional>
#include <set>
#include <string>
#include <utility>
#include <vector>

using namespace gnubase::engine;
using Catch::Approx;
using Catch::Matchers::ContainsSubstring;
using gnubase::test::ticks;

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

	ObjectId channelOf(const Json& added)
	{
		return added.at("channel").at("id").get<ObjectId>();
	}

	Json channel(Client& client, ObjectId id)
	{
		const Json project = run(client, "project.get");
		for (const Json& item : project.at("channels"))
			if (item.at("id") == id)
				return item;
		FAIL("no channel " << id);
	}

	Json sends(ObjectId channel, Json items)
	{
		return {{"channel", channel}, {"sends", std::move(items)}};
	}

	// An audio track that monitors a sine from the dummy device's input and passes it to the stereo output (a new
	// track doesn't monitor, tests/monitoring_tests.cpp), and an effect channel on the same output, so the output shows
	// what a send adds. The track is stereo unless format says otherwise.
	class Sends
	{
	public:
		explicit Sends(int blockSize = 64, const std::string& format = {})
		{
			run(client, "audio.setDevice",
				{{"blockSize", blockSize}, {"inputChannels", 2}, {"outputChannels", 2}, {"captureSeconds", 1},
					{"input", {{"processor", "sine"}, {"parameters", {{"Frequency", 441.0}, {"Level", 0.5}}}}}});
			Json parameters = {{"type", "audio"}};
			if (!format.empty())
				parameters["format"] = format;
			const Json added = run(client, "track.add", parameters);
			track = channelOf(added);
			trackId = added.at("track").at("id").get<ObjectId>();
			effect = channelOf(run(client, "track.add", {{"type", "effect"}}));
			set({{"monitor", true}});
		}

		void set(Json parameters)
		{
			parameters["channel"] = track;
			run(client, "channel.set", std::move(parameters));
		}

		std::vector<float> output(int64_t frames)
		{
			return run(client, "audio.capture", {{"channel", 0}, {"start", 0}, {"frames", frames}})
				.at("samples")
				.get<std::vector<float>>();
		}

		Engine engine;
		Client client{engine};
		ObjectId track = 0; // the audio track's channel
		ObjectId trackId = 0;
		ObjectId effect = 0;
	};

	ObjectId trackOf(const Json& added)
	{
		return added.at("track").at("id").get<ObjectId>();
	}

	void checkLevels(const std::vector<double>& actual, std::initializer_list<double> wanted)
	{
		REQUIRE(actual.size() == wanted.size());
		size_t c = 0;
		for (const double gain : wanted)
		{
			INFO("speaker " << c);
			CHECK(actual[c++] == Approx(gain).margin(2e-3));
		}
	}

	std::vector<double> speakerLevels(Client& client, int64_t start, int64_t frames = 2177, int channels = 6)
	{
		const double full = 0.5 / std::sqrt(2.0);
		std::vector<double> result;
		for (int c = 0; c < channels; ++c)
		{
			const std::vector<float> samples =
				run(client, "audio.capture", {{"channel", 2 + c}, {"start", start}, {"frames", frames}})
					.at("samples")
					.get<std::vector<float>>();
			double sum = 0.0;
			for (const float sample : samples)
				sum += static_cast<double>(sample) * sample;
			result.push_back(std::sqrt(sum / static_cast<double>(frames)) / full);
		}
		return result;
	}

	// A mono track with the surround panner on a 5.1 output bus, sending to a 5.1 effect channel on the same bus. Its
	// fader is silent, so only the send plays on the bus.
	class SurroundSend
	{
	public:
		explicit SurroundSend(bool linked = false)
		{
			run(client, "audio.setDevice",
				{{"blockSize", 64}, {"inputChannels", 1}, {"outputChannels", 8}, {"captureSeconds", 1},
					{"input", {{"processor", "sine"}, {"parameters", {{"Frequency", 441.0}, {"Level", 0.5}}}}}});
			const Json added = run(client, "track.add", {{"type", "audio"}, {"format", "mono"}});
			track = added.at("channel").at("id").get<ObjectId>();
			trackId = added.at("track").at("id").get<ObjectId>();
			const ObjectId input = run(
				client, "bus.add", {{"direction", "input"}, {"name", "In"}, {"format", "mono"}, {"ports", {"Input 1"}}})
									   .at("bus")
									   .at("id")
									   .get<ObjectId>();
			bus = run(client, "bus.add",
				{{"direction", "output"}, {"name", "Surround"}, {"format", "5.1"},
					{"ports", {"Output 3", "Output 4", "Output 5", "Output 6", "Output 7", "Output 8"}}})
					  .at("bus")
					  .at("id")
					  .get<ObjectId>();
			effect = run(client, "track.add", {{"type", "effect"}, {"format", "5.1"}})
						 .at("channel")
						 .at("id")
						 .get<ObjectId>();
			run(client, "channel.set", {{"channel", effect}, {"output", bus}});
			run(client, "channel.set",
				{{"channel", track}, {"input", input}, {"output", bus}, {"monitor", true}, {"volume", -144.0},
					{"pan", -1.0}, {"surround", {{"front", -1.0}}},
					{"sends",
						{{{"send", 1}, {"destination", effect}, {"on", true}, {"preFader", true},
							{"linkPan", linked}}}}});
		}

		void set(Json parameters)
		{
			parameters["channel"] = track;
			run(client, "channel.set", std::move(parameters));
		}

		void render(int64_t frames)
		{
			run(client, "audio.render", {{"frames", frames}});
			end += frames;
		}

		std::vector<double> levels(int64_t start = -1, int64_t frames = 2177)
		{
			if (start < 0)
				start = end - frames;
			return speakerLevels(client, start, frames);
		}

		Engine engine;
		Client client{engine};
		ObjectId track = 0;
		ObjectId trackId = 0;
		ObjectId bus = 0;
		ObjectId effect = 0;
		int64_t end = 0;
	};

	// A mono track on a 1OA output bus, sending to a 1OA effect group on the same bus. Its fader is silent, so only the
	// send plays on the bus; the track and the send have the surround panner, whose Field Size sizes the field it
	// encodes into (p. 857).
	class AmbisonicsSend
	{
	public:
		explicit AmbisonicsSend(bool linked = false)
		{
			run(client, "audio.setDevice",
				{{"blockSize", 64}, {"inputChannels", 1}, {"outputChannels", 8}, {"captureSeconds", 1},
					{"input", {{"processor", "sine"}, {"parameters", {{"Frequency", 441.0}, {"Level", 0.5}}}}}});
			const Json added = run(client, "track.add", {{"type", "audio"}, {"format", "mono"}});
			track = channelOf(added);
			trackId = trackOf(added);
			const ObjectId input = run(
				client, "bus.add", {{"direction", "input"}, {"name", "In"}, {"format", "mono"}, {"ports", {"Input 1"}}})
									   .at("bus")
									   .at("id")
									   .get<ObjectId>();
			bus = run(client, "bus.add", {{"direction", "output"}, {"name", "Field"}, {"format", "1OA"}})
					  .at("bus")
					  .at("id")
					  .get<ObjectId>();
			effect = channelOf(run(client, "track.add", {{"type", "effect"}, {"format", "1OA"}}));
			run(client, "channel.set", {{"channel", effect}, {"output", bus}});
			run(client, "channel.set",
				{{"channel", track}, {"input", input}, {"output", bus}, {"monitor", true}, {"volume", -144.0},
					{"sends",
						{{{"send", 1}, {"destination", effect}, {"on", true}, {"preFader", true},
							{"linkPan", linked}}}}});
		}

		void set(Json parameters)
		{
			parameters["channel"] = track;
			run(client, "channel.set", std::move(parameters));
		}

		void render(int64_t frames)
		{
			run(client, "audio.render", {{"frames", frames}});
			end += frames;
		}

		// The levels of the bus's four components, W to X, over the last frames.
		std::vector<double> levels(int64_t start = -1, int64_t frames = 2177)
		{
			if (start < 0)
				start = end - frames;
			return speakerLevels(client, start, frames, 4);
		}

		Engine engine;
		Client client{engine};
		ObjectId track = 0;
		ObjectId trackId = 0;
		ObjectId bus = 0;
		ObjectId effect = 0;
		int64_t end = 0;
	};

	// The sine as the track alone passes it on, which is never silent: a silent reference would pass any gain.
	const std::vector<float>& sine()
	{
		static const std::vector<float> samples = []
		{
			Sends mixer;
			run(mixer.client, "audio.render", {{"frames", 1000}});
			std::vector<float> output = mixer.output(1000);
			REQUIRE(std::count_if(output.begin(), output.end(), [](float sample) { return std::abs(sample) > 0.1f; }) >
				100);
			return output;
		}();
		return samples;
	}

	void checkGain(const std::vector<float>& output, const std::function<double(size_t)>& gainAt)
	{
		size_t wrong = 0;
		size_t first = 0;
		for (size_t i = 0; i < output.size(); ++i)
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

TEST_CASE("send panners persist and refuse edits while linked to the channel", "[integration][send-panners]")
{
	Sends mixer;
	mixer.set(
		{{"sends", {{{"send", 1}, {"pan", 0.75}, {"panner", "combined"}, {"panLeft", -0.5}, {"panRight", 0.5}}}}});
	mixer.set({{"sends", {{{"send", 1}, {"linkPan", true}}}}});
	const Json before = channel(mixer.client, mixer.track).at("sends");
	CHECK(before[0].at("pan") == 0.75);
	CHECK(before[0].at("panner") == "combined");
	CHECK(before[0].at("linkPan") == true);
	CHECK_THAT(reject(mixer.client, "channel.set", sends(mixer.track, {{{"send", 1}, {"pan", 0.0}}})),
		ContainsSubstring("linked send panner"));
	CHECK(channel(mixer.client, mixer.track).at("sends") == before);
	for (const char* field : {"pan", "panLeft", "panRight"})
		CHECK_THAT(
			reject(mixer.client, "channel.set", sends(mixer.track, {{{"send", 1}, {"linkPan", false}, {field, 2.0}}})),
			ContainsSubstring(field));
	CHECK(channel(mixer.client, mixer.track).at("sends") == before);
	const gnubase::test::TempDir dir;
	const std::string file = (dir.path() / "send-panners.dawproject").u8string();
	run(mixer.client, "project.save", {{"path", file}});
	run(mixer.client, "project.load", {{"path", file}});
	CHECK(channel(mixer.client, mixer.track).at("sends") == before);
	mixer.set({{"sends", {{{"send", 1}, {"linkPan", false}, {"pan", 0.0}}}}});
	run(mixer.client, "history.undo");
	CHECK(channel(mixer.client, mixer.track).at("sends") == before);
	run(mixer.client, "channel.copySettings", {{"channel", mixer.track}});
	run(mixer.client, "channel.pasteSettings", {{"channels", {mixer.effect}}});
	CHECK(channel(mixer.client, mixer.effect).at("sends") == before);
}

TEST_CASE("send panners on surround destinations place the send in the room", "[integration][send-panners]")
{
	Engine engine;
	Client client{engine};
	run(client, "audio.setDevice",
		{{"blockSize", 64}, {"inputChannels", 1}, {"outputChannels", 8}, {"captureSeconds", 1},
			{"input", {{"processor", "sine"}, {"parameters", {{"Frequency", 441.0}, {"Level", 0.5}}}}}});
	const ObjectId track =
		run(client, "track.add", {{"type", "audio"}, {"format", "mono"}}).at("channel").at("id").get<ObjectId>();
	const ObjectId input =
		run(client, "bus.add", {{"direction", "input"}, {"name", "In"}, {"format", "mono"}, {"ports", {"Input 1"}}})
			.at("bus")
			.at("id")
			.get<ObjectId>();
	const ObjectId bus = run(client, "bus.add",
		{{"direction", "output"}, {"name", "Surround"}, {"format", "5.1"},
			{"ports", {"Output 3", "Output 4", "Output 5", "Output 6", "Output 7", "Output 8"}}})
							 .at("bus")
							 .at("id")
							 .get<ObjectId>();
	const ObjectId effect =
		run(client, "track.add", {{"type", "effect"}, {"format", "5.1"}}).at("channel").at("id").get<ObjectId>();
	run(client, "channel.set", {{"channel", effect}, {"output", bus}});
	run(client, "channel.set", {{"channel", track}, {"input", input}, {"monitor", true}});
	run(client, "channel.set", sends(track, {{{"send", 1}, {"destination", effect}, {"on", true}, {"level", 0.0}}}));

	int64_t end = 0;
	const auto render = [&](int64_t frames)
	{
		run(client, "audio.render", {{"frames", frames}});
		end += frames;
	};
	const auto levels = [&]()
	{
		constexpr int64_t frames = 2177;
		const double full = 0.5 / std::sqrt(2.0);
		std::vector<double> result;
		for (int c = 0; c < 6; ++c)
		{
			const std::vector<float> samples =
				run(client, "audio.capture", {{"channel", 2 + c}, {"start", end - frames}, {"frames", frames}})
					.at("samples")
					.get<std::vector<float>>();
			double sum = 0.0;
			for (const float sample : samples)
				sum += static_cast<double>(sample) * sample;
			result.push_back(std::sqrt(sum / static_cast<double>(frames)) / full);
		}
		return result;
	};
	const auto expect = [](const std::vector<double>& actual, std::initializer_list<double> wanted)
	{
		REQUIRE(actual.size() == wanted.size());
		size_t c = 0;
		for (const double gain : wanted)
		{
			INFO("speaker " << c);
			CHECK(actual[c++] == Catch::Approx(gain).margin(2e-3));
		}
	};

	// Default: a mono send at the front center plays on C.
	render(3000);
	expect(levels(), {0.0, 0.0, 1.0, 0.0, 0.0, 0.0});

	// Pan and front-rear places it at Ls, then L.
	run(client, "channel.set", sends(track, {{{"send", 1}, {"pan", -1.0}, {"surround", {{"front", -1.0}}}}}));
	render(3000);
	expect(levels(), {0.0, 0.0, 0.0, 0.0, 1.0, 0.0});
	run(client, "channel.set", sends(track, {{{"send", 1}, {"surround", {{"front", 1.0}}}}}));
	render(3000);
	expect(levels(), {1.0, 0.0, 0.0, 0.0, 0.0, 0.0});

	// It is undone, saved, loaded and refuses values out of range.
	run(client, "history.undo");
	CHECK(channel(client, track).at("sends")[0].at("surround").at("front") == -1.0);
	run(client, "channel.set", sends(track, {{{"send", 1}, {"surround", {{"front", 1.0}, {"rotation", 30.0}}}}}));
	const Json before = channel(client, track).at("sends");
	CHECK(before[0].at("surround").at("front") == 1.0);
	CHECK(before[0].at("surround").at("rotation") == 30.0);
	CHECK(before[0].at("pan") == -1.0);
	const gnubase::test::TempDir dir;
	const std::string file = (dir.path() / "surround-send.dawproject").u8string();
	run(client, "project.save", {{"path", file}});
	run(client, "project.load", {{"path", file}});
	CHECK(channel(client, track).at("sends") == before);
	CHECK_THAT(reject(client, "channel.set", sends(track, {{{"send", 1}, {"surround", {{"front", 2.0}}}}})),
		ContainsSubstring("front"));
	CHECK_THAT(reject(client, "channel.set", sends(track, {{{"send", 1}, {"surround", {{"bogus", 1.0}}}}})),
		ContainsSubstring("surround.bogus is not allowed"));
	CHECK_THAT(reject(client, "channel.set",
				   sends(track, {{{"send", 1}, {"linkPan", true}, {"surround", {{"height", 0.5}}}}})),
		ContainsSubstring("linked send panner"));
}

TEST_CASE("linked surround send panners follow the channel's room position and bypass", "[integration][send-panners]")
{
	SurroundSend mixer(true);
	mixer.render(3000);
	checkLevels(mixer.levels(), {0.0, 0.0, 0.0, 0.0, 1.0, 0.0}); // Ls, the channel's left rear
	mixer.set({{"panBypass", true}});
	mixer.render(3000);
	checkLevels(mixer.levels(), {0.0, 0.0, 1.0, 0.0, 0.0, 0.0}); // C, with pan 0 and the default surround settings
}

TEST_CASE("a channel without the surround panner gives its linked send the default surround settings",
	"[integration][send-panners]")
{
	SurroundSend mixer(true);
	mixer.render(3000);
	checkLevels(mixer.levels(), {0.0, 0.0, 0.0, 0.0, 1.0, 0.0}); // Ls, front -1
	// Speaker states saved on the channel stay off the send once the channel has no surround panner.
	mixer.set({{"speakerStates", {{"L", {{"mute", true}}}}}});
	CHECK(channel(mixer.client, mixer.track).at("speakerStates").contains("L"));
	const Json busses = run(mixer.client, "project.get").at("busses");
	ObjectId stereo = 0;
	for (const Json& bus : busses)
		if (bus.at("direction") == "output" && bus.at("format") == "stereo")
			stereo = bus.at("id").get<ObjectId>();
	REQUIRE(stereo != 0);
	mixer.set({{"output", stereo}});
	mixer.render(3000);
	checkLevels(mixer.levels(), {1.0, 0.0, 0.0, 0.0, 0.0, 0.0}); // L: pan -1 at the default front
	// A new session starts from the defaults too and plays the same.
	const gnubase::test::TempDir dir;
	const std::string file = (dir.path() / "linked-send-stereo-channel.dawproject").u8string();
	run(mixer.client, "project.save", {{"path", file}});
	Engine engine;
	Client client{engine};
	run(client, "audio.setDevice",
		{{"blockSize", 64}, {"inputChannels", 1}, {"outputChannels", 8}, {"captureSeconds", 1},
			{"input", {{"processor", "sine"}, {"parameters", {{"Frequency", 441.0}, {"Level", 0.5}}}}}});
	run(client, "project.load", {{"path", file}});
	run(client, "audio.render", {{"frames", 3000}});
	checkLevels(speakerLevels(client, 3000 - 2177), {1.0, 0.0, 0.0, 0.0, 0.0, 0.0});
}

TEST_CASE("a send's surround panner solos, mutes and disables its speakers (p. 829)", "[integration][send-panners]")
{
	SurroundSend mixer(false);
	const auto states = [&](const Json& speakers)
	{
		run(mixer.client, "channel.set", sends(mixer.track, {{{"send", 1}, {"speakerStates", speakers}}}));
		mixer.render(3000);
		return mixer.levels();
	};
	const auto send = [&] { return channel(mixer.client, mixer.track).at("sends")[0]; };
	run(mixer.client, "channel.set",
		sends(mixer.track, {{{"send", 1}, {"pan", -1.0}, {"surround", {{"front", -1.0}}}}}));
	mixer.render(3000);
	checkLevels(mixer.levels(), {0.0, 0.0, 0.0, 0.0, 1.0, 0.0}); // Ls
	CHECK(!send().contains("speakerStates"));
	checkLevels(states({{"Ls", {{"mute", true}}}}), {0.0, 0.0, 0.0, 0.0, 0.0, 0.0});
	CHECK(send().at("speakerStates") == Json{{"Ls", {{"solo", false}, {"mute", true}, {"disabled", false}}}});
	CHECK(channel(mixer.client, mixer.track).at("speakerStates").empty()); // the channel's own panner's
	checkLevels(states({{"Ls", {{"mute", false}}}, {"L", {{"solo", true}}}}), {0.0, 0.0, 0.0, 0.0, 0.0, 0.0});
	// A disabled speaker's share goes to the others, at the same power.
	const std::vector<double> disabled = states({{"Ls", {{"disabled", true}}}, {"L", {{"solo", false}}}});
	CHECK(disabled[4] == Catch::Approx(0.0).margin(2e-3));
	double power = 0.0;
	for (const double level : disabled)
		power += level * level;
	CHECK(power == Catch::Approx(1.0).margin(0.01));

	// Saved, loaded, undone and refused for an unknown speaker.
	const gnubase::test::TempDir dir;
	const std::string file = (dir.path() / "send-speakers.dawproject").u8string();
	const Json before = send();
	run(mixer.client, "project.save", {{"path", file}});
	run(mixer.client, "project.load", {{"path", file}});
	CHECK(send() == before);
	states({{"Ls", {{"disabled", false}}}});
	CHECK(!send().contains("speakerStates"));
	run(mixer.client, "history.undo");
	CHECK(send() == before);
	CHECK_THAT(reject(mixer.client, "channel.set",
				   sends(mixer.track, {{{"send", 1}, {"speakerStates", {{"Nowhere", {{"solo", true}}}}}}})),
		ContainsSubstring("no speaker named"));
	CHECK_THAT(
		reject(mixer.client, "channel.set",
			sends(mixer.track, {{{"send", 1}, {"linkPan", true}, {"speakerStates", {{"L", {{"solo", true}}}}}}})),
		ContainsSubstring("linked send panner"));
}

TEST_CASE("a linked send's surround panner has its channel's speaker states", "[integration][send-panners]")
{
	SurroundSend mixer(true);
	mixer.set({{"speakerStates", {{"Ls", {{"mute", true}}}}}});
	mixer.render(3000);
	checkLevels(mixer.levels(), {0.0, 0.0, 0.0, 0.0, 0.0, 0.0});
	mixer.set({{"speakerStates", {{"Ls", {{"mute", false}}}}}});
	mixer.render(3000);
	checkLevels(mixer.levels(), {0.0, 0.0, 0.0, 0.0, 1.0, 0.0});
}

TEST_CASE("a send's own panner plays its Ambisonics field at its Field Size (p. 857)", "[integration][send-panners]")
{
	AmbisonicsSend mixer;
	mixer.set({{"sends", {{{"send", 1}, {"surround", {{"fieldSize", 100.0}}}}}}});
	mixer.render(3000);
	const std::vector<double> full = mixer.levels();
	REQUIRE(full[0] > 0.9); // W, the field at its full size
	REQUIRE(full[3] > 0.5); // X: the send plays in front
	mixer.set({{"sends", {{{"send", 1}, {"surround", {{"fieldSize", 50.0}}}}}}});
	mixer.render(3000);
	const std::vector<double> half = mixer.levels();
	for (size_t c = 0; c < full.size(); ++c)
	{
		INFO("component " << c);
		CHECK(half[c] == Approx(full[c] / 2.0).margin(2e-3)); // half the field, twice the distance, 6 dB down
	}
	CHECK(channel(mixer.client, mixer.track).at("sends")[0].at("surround").at("fieldSize") == Approx(50.0));
	// Saved and loaded, the send's panner plays the same.
	const gnubase::test::TempDir dir;
	const std::string file = (dir.path() / "send-field-size.dawproject").u8string();
	run(mixer.client, "project.save", {{"path", file}});
	Engine engine;
	Client client{engine};
	run(client, "audio.setDevice",
		{{"blockSize", 64}, {"inputChannels", 1}, {"outputChannels", 8}, {"captureSeconds", 1},
			{"input", {{"processor", "sine"}, {"parameters", {{"Frequency", 441.0}, {"Level", 0.5}}}}}});
	run(client, "project.load", {{"path", file}});
	run(client, "audio.render", {{"frames", 3000}});
	const std::vector<double> loaded = speakerLevels(client, 3000 - 2177, 2177, 4);
	for (size_t c = 0; c < half.size(); ++c)
	{
		INFO("component " << c);
		CHECK(loaded[c] == Approx(half[c]).margin(2e-3));
	}
}

TEST_CASE("a linked send's panner plays at its channel's Field Size", "[integration][send-panners]")
{
	AmbisonicsSend mixer(true);
	mixer.render(3000);
	const std::vector<double> full = mixer.levels();
	REQUIRE(full[0] > 0.9); // W
	mixer.set({{"surround", {{"fieldSize", 50.0}}}});
	mixer.render(3000);
	const std::vector<double> half = mixer.levels();
	for (size_t c = 0; c < full.size(); ++c)
	{
		INFO("component " << c);
		CHECK(half[c] == Approx(full[c] / 2.0).margin(2e-3));
	}
	// The send has no settings of its own to save: its panner follows the channel's.
	CHECK(!channel(mixer.client, mixer.track).at("sends")[0].contains("surround"));
}

TEST_CASE("linked surround send panners follow the channel's surround automation", "[integration][send-panners]")
{
	SurroundSend mixer(true);
	run(mixer.client, "track.set", {{"track", mixer.trackId}, {"timeBase", "linear"}});
	const ObjectId lane = run(mixer.client, "automationLane.add",
		{{"track", mixer.trackId}, {"target", {{"type", "strip"}, {"parameter", StripParameter::SurroundFront}}}})
							  .at("lane")
							  .at("id")
							  .get<ObjectId>();
	run(mixer.client, "automationPoint.add",
		{{"lane", lane}, {"points", {{{"position", 0}, {"value", -1.0}}, {{"position", 24000}, {"value", 1.0}}}}});
	run(mixer.client, "transport.play");
	mixer.render(30000);
	const std::vector<double> early = mixer.levels(100, 1000);
	const std::vector<double> late = mixer.levels(25000, 2000);
	CHECK(early[4] > 0.9);
	CHECK(early[0] < 0.2);
	CHECK(late[0] > 0.95);
	CHECK(late[4] < 0.05);
}

TEST_CASE("a send's surround panner change while playing glides", "[integration][send-panners]")
{
	SurroundSend mixer;
	mixer.set({{"sends", {{{"send", 1}, {"pan", -1.0}}}}});
	run(mixer.client, "transport.play");
	mixer.render(4800);
	checkLevels(mixer.levels(), {1.0, 0.0, 0.0, 0.0, 0.0, 0.0}); // L
	mixer.set({{"sends", {{{"send", 1}, {"surround", {{"front", -1.0}}}}}}});
	mixer.render(4800);
	checkLevels(mixer.levels(), {0.0, 0.0, 0.0, 0.0, 1.0, 0.0}); // Ls
	const auto capture = [&](int channel)
	{
		return run(mixer.client, "audio.capture", {{"channel", channel}, {"start", 0}, {"frames", 9600}})
			.at("samples")
			.get<std::vector<float>>();
	};
	const std::vector<float> left = capture(2);
	const std::vector<float> rear = capture(6);
	double most = 0.0;
	for (size_t i = 1; i < left.size(); ++i)
		most = std::max({most, static_cast<double>(std::abs(left[i] - left[i - 1])),
			static_cast<double>(std::abs(rear[i] - rear[i - 1]))});
	CHECK(most < 0.05); // the sine's steepest is 0.029; a jump from its peak would be 0.5
}

TEST_CASE("a send's speaker states glide its panner's gains", "[integration][send-panners]")
{
	const auto checkGlided = [](const std::vector<float>& samples)
	{
		double most = 0.0;
		double peak = 0.0;
		for (size_t i = 0; i < samples.size(); ++i)
		{
			peak = std::max(peak, static_cast<double>(std::abs(samples[i])));
			if (i > 0)
				most = std::max(most, static_cast<double>(std::abs(samples[i] - samples[i - 1])));
		}
		INFO("peak " << peak << " step " << most);
		CHECK(peak > 0.1);
		CHECK(most < 0.05); // the sine's steepest is 0.029; a gain that jumped would step by 0.5
	};
	const auto capture = [](SurroundSend& mixer, int channel, int64_t start, int64_t frames)
	{
		return run(mixer.client, "audio.capture", {{"channel", channel}, {"start", start}, {"frames", frames}})
			.at("samples")
			.get<std::vector<float>>();
	};
	const auto setSend = [](SurroundSend& mixer, Json settings)
	{ mixer.set({{"sends", Json::array({std::move(settings)})}}); };
	{
		// A send's own speaker states, muted while the send plays (p. 829).
		SurroundSend mixer(false);
		setSend(mixer, {{"send", 1}, {"pan", -1.0}, {"surround", {{"front", -1.0}}}});
		run(mixer.client, "transport.play");
		mixer.render(4800);
		checkLevels(mixer.levels(), {0.0, 0.0, 0.0, 0.0, 1.0, 0.0}); // Ls
		setSend(mixer, {{"send", 1}, {"speakerStates", {{"Ls", {{"mute", true}}}}}});
		mixer.render(4800);
		checkGlided(capture(mixer, 6, 4700, 3000));
		checkLevels(mixer.levels(7000), {0.0, 0.0, 0.0, 0.0, 0.0, 0.0});
	}
	{
		// A linked send takes its channel's change, and glides there too.
		SurroundSend mixer(true);
		run(mixer.client, "transport.play");
		mixer.render(4800);
		checkLevels(mixer.levels(), {0.0, 0.0, 0.0, 0.0, 1.0, 0.0}); // Ls, the channel's left rear
		mixer.set({{"speakerStates", {{"Ls", {{"mute", true}}}}}});
		mixer.render(4800);
		checkGlided(capture(mixer, 6, 4700, 3000));
	}
}

TEST_CASE("send schemas take only the surround panner fields", "[unit]")
{
	const Engine engine;
	const std::vector<CommandInfo> commands = engine.commands();
	const auto command = std::find_if(
		commands.begin(), commands.end(), [](const CommandInfo& info) { return info.name == "channel.set"; });
	REQUIRE(command != commands.end());
	std::set<std::string> pannerFields;
	for (size_t field = 0; field < g_pannerFieldCount; ++field)
		pannerFields.insert(g_surroundFields[field].key);
	const Json& properties = command->parameters.at("properties");
	for (const Json* schema : {&properties.at("sends").at("items").at("properties").at("surround"),
			 &properties.at("cueSends").at("items").at("properties").at("surround")})
	{
		std::set<std::string> fields;
		for (auto field = schema->at("properties").begin(); field != schema->at("properties").end(); ++field)
			fields.insert(field.key());
		CHECK(fields == pannerFields);
	}
}

TEST_CASE("send panners choose the surround panner only for room destinations", "[unit]")
{
	CHECK(sendPannerFor(ChannelFormat::Mono, ChannelFormat::Surround51) == Panner::Surround);
	CHECK(sendPannerFor(ChannelFormat::Stereo, ChannelFormat::Surround714) == Panner::Surround);
	CHECK(sendPannerFor(ChannelFormat::Mono, ChannelFormat::Ambisonics1) == Panner::Surround);
	CHECK(sendPannerFor(ChannelFormat::Stereo, ChannelFormat::Stereo) == Panner::Stereo);
	CHECK(sendPannerFor(ChannelFormat::Mono, ChannelFormat::Mono) == Panner::None);
	CHECK(sendPannerFor(ChannelFormat::Surround51, ChannelFormat::Surround71) == Panner::None);
	CHECK(sendPannerFor(ChannelFormat::Ambisonics1, ChannelFormat::Stereo) == Panner::None);
}

TEST_CASE("new tracks take the link send panners preference without changing existing tracks",
	"[integration][send-pan-default]")
{
	Engine engine;
	Client client(engine);
	CHECK(run(client, "settings.get", {{"key", "audio.linkSendPanners"}}).at("value") == false);
	run(client, "settings.set", {{"key", "audio.linkSendPanners"}, {"value", true}});
	const ObjectId audio = channelOf(run(client, "track.add", {{"type", "audio"}}));
	const ObjectId effect = channelOf(run(client, "track.add", {{"type", "effect"}}));
	run(client, "settings.set", {{"key", "audio.linkSendPanners"}, {"value", false}});
	const ObjectId later = channelOf(run(client, "track.add", {{"type", "audio"}}));
	for (const ObjectId id : {audio, effect, later})
	{
		const Json values = channel(client, id).at("sends");
		for (const Json& send : values)
			CHECK(send.at("linkPan") == (id != later));
	}
}

TEST_CASE(
	"send panners take independent audio before the dry panner and post fader inserts", "[integration][send-panners]")
{
	const bool pre = GENERATE(false, true);
	const std::string format = GENERATE("mono", "stereo");
	const bool combined = GENERATE(false, true);
	Sends mixer(64, format);
	run(mixer.client, "audio.setDevice",
		{{"blockSize", 64}, {"inputChannels", 2}, {"outputChannels", 4}, {"captureSeconds", 1},
			{"input", {{"processor", "sine"}, {"parameters", {{"Frequency", 441.0}, {"Level", 0.5}}}}}});
	const Json wet =
		run(mixer.client, "bus.add", {{"direction", "output"}, {"ports", {"Output 3", "Output 4"}}}).at("bus").at("id");
	run(mixer.client, "channel.set", {{"channel", mixer.effect}, {"output", wet}});
	// The divider and the sends before the plugin: moving a plugin that is already there past the fader makes the
	// engine load it again, and its audio passes unchanged until it is ready, which on a busy runner outlasts the first
	// render.
	mixer.set({{"preFaderSlots", 0}, {"pan", -1.0}, {"volume", -6.020599913279624},
		{"sends",
			{{{"send", 1}, {"destination", mixer.effect}, {"on", true}, {"preFader", pre}, {"pan", 1.0},
				{"panner", combined ? "combined" : "balance"}, {"panLeft", 1.0}, {"panRight", 1.0}}}}});
	const Json slot = run(mixer.client, "plugin.insert", {{"channel", mixer.track}, {"plugin", "builtin:gainPan"}})
						  .at("slot")
						  .at("id");
	gnubase::test::waitForPlugin(mixer.client, slot);
	run(mixer.client, "parameter.set",
		{{"channel", mixer.track}, {"target", {{"type", "plugin"}, {"slot", slot}, {"parameter", 0}}},
			{"value", -12.0}});
	const auto peaks = [&]
	{
		const Json start = run(mixer.client, "audio.get").at("capturedFrames");
		run(mixer.client, "audio.render", {{"frames", 1024}});
		std::vector<float> result;
		for (int c = 0; c < 4; ++c)
		{
			const std::vector<float> audio = run(
				mixer.client, "audio.capture", {{"channel", c}, {"start", start.get<int64_t>() + 512}, {"frames", 512}})
												 .at("samples")
												 .get<std::vector<float>>();
			float maximum = 0.0f;
			for (const float sample : audio)
				maximum = std::max(maximum, std::abs(sample));
			result.push_back(maximum);
		}
		return result;
	};
	const std::vector<float> independent = peaks();
	const double inputGain = format == "mono" ? std::sqrt(2.0) : 1.0;
	const double wetLevel = (pre ? 0.5 : 0.25) * inputGain;
	CHECK(std::abs(independent[0] - (0.25 * gain(-12.0) * inputGain)) < 0.001);
	CHECK(independent[1] == 0.0f);
	CHECK(independent[2] == 0.0f);
	CHECK(std::abs(independent[3] - (wetLevel * (combined && format == "stereo" ? 2.0 : 1.0))) < 0.001);
	mixer.set({{"sends", {{{"send", 1}, {"linkPan", true}}}}});
	const std::vector<float> linked = peaks();
	CHECK(std::abs(linked[0] - independent[0]) < 0.001);
	CHECK(linked[1] == 0.0f);
	CHECK(std::abs(linked[2] - wetLevel) < 0.001);
	CHECK(linked[3] == 0.0f);
	mixer.set({{"panBypass", true}});
	const std::vector<float> bypassed = peaks();
	CHECK(std::abs(bypassed[0] - bypassed[1]) < 0.001);
	CHECK(bypassed[2] > 0.1f);
	CHECK(std::abs(bypassed[2] - bypassed[3]) < 0.001);
	mixer.set({{"sends", {{{"send", 1}, {"linkPan", false}}}}});
	const std::vector<float> unlinked = peaks();
	CHECK(unlinked[2] == 0.0f);
	CHECK(std::abs(unlinked[3] - independent[3]) < 0.001);
}

TEST_CASE("linked send panners follow channel pan automation sample by sample", "[integration][send-panners]")
{
	const int blockSize = GENERATE(64, 127);
	const bool pre = GENERATE(false, true);
	Sends mixer(blockSize);
	run(mixer.client, "audio.setDevice",
		{{"blockSize", blockSize}, {"inputChannels", 2}, {"outputChannels", 4}, {"captureSeconds", 1},
			{"input", {{"processor", "sine"}, {"parameters", {{"Frequency", 441.0}, {"Level", 0.5}}}}}});
	const Json wet =
		run(mixer.client, "bus.add", {{"direction", "output"}, {"ports", {"Output 3", "Output 4"}}}).at("bus").at("id");
	run(mixer.client, "channel.set", {{"channel", mixer.effect}, {"output", wet}});
	mixer.set({{"sends",
		{{{"send", 1}, {"destination", mixer.effect}, {"on", true}, {"preFader", pre}, {"linkPan", true}}}}});
	run(mixer.client, "track.set", {{"track", mixer.trackId}, {"timeBase", "linear"}});
	const Json lane = run(mixer.client, "automationLane.add", {{"track", mixer.trackId}, {"target", {{"type", "pan"}}}})
						  .at("lane")
						  .at("id");
	run(mixer.client, "automationPoint.add",
		{{"lane", lane},
			{"points",
				{{{"position", 0}, {"value", -1.0}, {"shape", "linear"}},
					{{"position", 1024}, {"value", 1.0}, {"shape", "step"}}}}});
	run(mixer.client, "transport.play");
	run(mixer.client, "audio.render", {{"frames", 1536}});
	for (int c = 0; c < 2; ++c)
	{
		const auto capture = [&](int output)
		{
			return run(mixer.client, "audio.capture", {{"channel", output}, {"frames", 1536}, {"start", 0}})
				.at("samples")
				.get<std::vector<float>>();
		};
		const std::vector<float> dry = capture(c);
		const std::vector<float> sent = capture(c + 2);
		CHECK(std::any_of(dry.begin(), dry.end(), [](float value) { return std::abs(value) > 0.1f; }));
		CHECK(gnubase::test::compareAudio({sent, 1, 48000}, {dry, 1, 48000}, 1e-6f).equal);
	}
}

TEST_CASE("audio send automation plays sample accurate ramps and returns to the static level",
	"[integration][send-automation]")
{
	const int blockSize = GENERATE(64, 127);
	const bool pre = GENERATE(false, true);
	const bool insert = GENERATE(false, true);
	const bool curved = GENERATE(false, true);
	Sends mixer(blockSize);
	run(mixer.client, "track.set", {{"track", mixer.trackId}, {"timeBase", "linear"}});
	mixer.set({{"volume", -6.0}});
	if (insert)
	{
		const Json slot = run(mixer.client, "plugin.insert", {{"channel", mixer.track}, {"plugin", "builtin:gainPan"}})
							  .at("slot")
							  .at("id");
		gnubase::test::waitForPlugin(mixer.client, slot);
	}
	run(mixer.client, "channel.set",
		sends(mixer.track,
			{{{"send", 16}, {"destination", mixer.effect}, {"on", true}, {"level", -12.0}, {"preFader", pre}}}));
	const Json lane = run(mixer.client, "automationLane.add",
		{{"track", mixer.trackId}, {"target", {{"type", "sendLevel"}, {"number", 16}}}})
						  .at("lane")
						  .at("id");
	run(mixer.client, "automationPoint.add",
		{{"lane", lane},
			{"points",
				{{{"position", 0}, {"value", -6.0}, {"shape", curved ? "curve" : "linear"}, {"curve", 0.6}},
					{{"position", 256}, {"value", 0.0}, {"shape", "step"}},
					{{"position", 511}, {"value", -18.0}, {"shape", "step"}}}}});
	run(mixer.client, "transport.play");
	run(mixer.client, "audio.render", {{"frames", 700}});
	checkGain(mixer.output(700),
		[curved, pre](size_t frame)
		{
			const auto bend = [curved](size_t at)
			{
				const double x = static_cast<double>(at) / 256.0;
				return curved ? (1.0 - std::exp(-3.6 * x)) / (1.0 - std::exp(-3.6)) : x;
			};
			const size_t piece = frame / 64 * 64;
			const double fraction = static_cast<double>(frame - piece) / 64.0;
			const double ramp = bend(piece) + ((bend(piece + 64) - bend(piece)) * fraction);
			double level = gain(-18.0);
			if (frame < 256)
				level = gain(-6.0) + ((1.0 - gain(-6.0)) * ramp);
			else if (frame < 511)
				level = 1.0;
			return gain(-6.0) + ((pre ? 1.0 : gain(-6.0)) * level);
		});
	run(mixer.client, "automationLane.set", {{"lane", lane}, {"read", false}});
	run(mixer.client, "audio.render", {{"frames", 300}});
	const std::vector<float> output = mixer.output(1000);
	const double staticGain = gain(-6.0) + ((pre ? 1.0 : gain(-6.0)) * gain(-12.0));
	for (size_t frame = 700 + static_cast<size_t>(blockSize); frame < output.size(); ++frame)
		CHECK(std::abs(output[frame] - (sine()[frame] * staticGain)) < 1e-6);
}

TEST_CASE("audio send automation records parameter and channel edits in write passes", "[integration][send-automation]")
{
	const std::string mode = GENERATE("touch", "latch", "crossover");
	const std::string type = GENERATE("sendLevel", "sendOn", "sendPreFader");
	std::string field = "level";
	if (type == "sendOn")
		field = "on";
	if (type == "sendPreFader")
		field = "preFader";
	const double first = type == "sendLevel" ? -3.0 : 1.0;
	const double second = type == "sendLevel" ? -9.0 : 0.0;
	Sends mixer;
	const Json target = {{"type", type}, {"number", 1}};
	const Json lane =
		run(mixer.client, "automationLane.add", {{"track", mixer.trackId}, {"target", target}, {"write", true}})
			.at("lane")
			.at("id");
	run(mixer.client, "automation.set", {{"writeMode", mode}});
	run(mixer.client, "transport.play");
	run(mixer.client, "audio.render", {{"frames", 64}});
	run(mixer.client, "parameter.set", {{"channel", mixer.track}, {"target", target}, {"value", first}});
	run(mixer.client, "audio.render", {{"frames", 64}});
	run(mixer.client, "parameter.set", {{"channel", mixer.track}, {"target", {{"type", "pan"}}}, {"value", 0.2}});
	const Json changed = type == "sendLevel" ? Json(second) : Json(false);
	run(mixer.client, "channel.set", sends(mixer.track, {{{"send", 1}, {field, changed}}}));
	CHECK(run(mixer.client, "automation.touched").at("touched").at(0).at("target") == target);
	run(mixer.client, "audio.render", {{"frames", 64}});
	run(mixer.client, "automation.punchOut", {{"lane", lane}});
	const Json lanes = run(mixer.client, "automationLane.list", {{"track", mixer.trackId}}).at("lanes");
	REQUIRE(lanes.size() == 1);
	const Json& points = lanes.at(0).at("points");
	CHECK(std::any_of(points.begin(), points.end(), [first](const Json& p) { return p.at("value") == first; }));
	CHECK(std::any_of(points.begin(), points.end(), [second](const Json& p) { return p.at("value") == second; }));
	CHECK(run(mixer.client, "automation.get").at("writingLanes").empty());
}

TEST_CASE("send On and pre post controls are stepped automation targets", "[integration][send-switch-automation]")
{
	const std::string type = GENERATE("sendOn", "sendPreFader");
	Sends mixer;
	const Json target = {{"type", type}, {"number", 16}};
	const Json targets = run(mixer.client, "automationLane.targets", {{"track", mixer.trackId}}).at("targets");
	const auto found = std::find_if(
		targets.begin(), targets.end(), [&target](const Json& item) { return item.at("target") == target; });
	REQUIRE(found != targets.end());
	CHECK(found->at("group") == "Sends");
	CHECK(found->at("stepped") == true);
	run(mixer.client, "parameter.set", {{"channel", mixer.track}, {"target", target}, {"value", 1.0}});
	CHECK(run(mixer.client, "parameter.get", {{"channel", mixer.track}, {"target", target}})
			  .at("parameter")
			  .at("value") == 1.0);
	const Json lane =
		run(mixer.client, "automationLane.add", {{"track", mixer.trackId}, {"target", target}}).at("lane").at("id");
	run(mixer.client, "automationPoint.add",
		{{"lane", lane},
			{"points", {{{"position", 0}, {"value", 0.0}, {"shape", "linear"}}, {{"position", 100}, {"value", 1.0}}}}});
	const Json before = run(mixer.client, "project.get");
	CHECK(before.at("automation").at(0).at("points").at(0).at("shape") == "step");
	const gnubase::test::TempDir dir;
	const std::string path = (dir.path() / "send-switches.dawproject").u8string();
	run(mixer.client, "project.save", {{"path", path}});
	run(mixer.client, "project.load", {{"path", path}});
	CHECK(run(mixer.client, "project.get") == before);
	for (const int number : {0, 17})
		CHECK(!mixer.client
				.call(
					"automationLane.add", {{"track", mixer.trackId}, {"target", {{"type", type}, {"number", number}}}})
				.ok());
}

TEST_CASE("send switch automation plays without rebuilding its taps", "[integration][send-switch-automation]")
{
	const int blockSize = GENERATE(64, 127);
	const bool position = GENERATE(false, true);
	const bool reading = GENERATE(false, true);
	const int number = GENERATE(1, 8);
	Sends mixer(blockSize);
	mixer.set({{"volume", -6.0},
		{"sends",
			{{{"send", number}, {"destination", mixer.effect}, {"on", position}, {"level", 0.0},
				{"preFader", false}}}}});
	run(mixer.client, "track.set", {{"track", mixer.trackId}, {"timeBase", "linear"}});
	const Json lane = run(mixer.client, "automationLane.add",
		{{"track", mixer.trackId}, {"read", reading},
			{"target", {{"type", position ? "sendPreFader" : "sendOn"}, {"number", number}}}})
						  .at("lane")
						  .at("id");
	run(mixer.client, "automationPoint.add",
		{{"lane", lane},
			{"points",
				{{{"position", 0}, {"value", 0.0}}, {{"position", 300}, {"value", 1.0}},
					{{"position", 700}, {"value", 0.0}}}}});
	run(mixer.client, "transport.play");
	run(mixer.client, "audio.render", {{"frames", 1100}});
	const std::vector<float> output = mixer.output(1000);
	checkGain(output,
		[position, reading](size_t frame)
		{
			const double fader = gain(-6.0);
			if (!reading)
				return position ? 2.0 * fader : fader;
			double on = 0.0;
			if (frame >= 300 && frame < 700)
				on = std::min(1.0, static_cast<double>(frame - 300) / 240.0);
			if (frame >= 700)
				on = std::max(0.0, 1.0 - (static_cast<double>(frame - 700) / 240.0));
			if (position)
				return fader + (fader * (1.0 - on)) + on;
			return fader * (1.0 + on);
		});
}

TEST_CASE("audio send automation keeps independent sends and respects On and virgin territory",
	"[integration][send-automation]")
{
	const int blockSize = GENERATE(64, 127);
	Sends mixer(blockSize);
	run(mixer.client, "track.set", {{"track", mixer.trackId}, {"timeBase", "linear"}});
	run(mixer.client, "automation.set", {{"virginTerritory", true}});
	mixer.set({{"sends",
		{{{"send", 1}, {"destination", mixer.effect}, {"on", true}, {"level", -12.0}},
			{{"send", 8}, {"destination", mixer.effect}, {"on", false}, {"level", -9.0}}}}});
	const auto add = [&](int number, double level)
	{
		const Json lane = run(mixer.client, "automationLane.add",
			{{"track", mixer.trackId}, {"target", {{"type", "sendLevel"}, {"number", number}}}})
							  .at("lane")
							  .at("id");
		run(mixer.client, "automationPoint.add",
			{{"lane", lane},
				{"points",
					{{{"position", 256}, {"value", level}, {"shape", "step"}},
						{{"position", 511}, {"value", level}, {"terminator", true}}}}});
	};
	add(1, -6.0);
	add(8, 0.0); // Off must still silence this send, even while its lane reads unity gain.
	run(mixer.client, "transport.play");
	run(mixer.client, "audio.render", {{"frames", 700}});
	checkGain(mixer.output(700), [](size_t frame) { return 1.0 + gain(frame >= 256 && frame < 511 ? -6.0 : -12.0); });
}

TEST_CASE("audio send automation chases a locate and keeps playing across a destination change",
	"[integration][send-automation]")
{
	Sends mixer;
	run(mixer.client, "track.set", {{"track", mixer.trackId}, {"timeBase", "linear"}});
	mixer.set({{"sends", {{{"send", 1}, {"destination", mixer.effect}, {"on", true}}}}});
	const Json lane = run(mixer.client, "automationLane.add",
		{{"track", mixer.trackId}, {"target", {{"type", "sendLevel"}, {"number", 1}}}})
						  .at("lane")
						  .at("id");
	run(mixer.client, "automationPoint.add",
		{{"lane", lane},
			{"points",
				{{{"position", 0}, {"value", -6.0}, {"shape", "step"}},
					{{"position", 512}, {"value", -12.0}, {"shape", "step"}}}}});
	run(mixer.client, "transport.play");
	run(mixer.client, "audio.render", {{"frames", 128}});
	run(mixer.client, "transport.locate", {{"position", 600}});
	run(mixer.client, "audio.render", {{"frames", 128}});
	const ObjectId effect = channelOf(run(mixer.client, "track.add", {{"type", "effect"}}));
	mixer.set({{"sends", {{{"send", 1}, {"destination", effect}}}}});
	run(mixer.client, "audio.render", {{"frames", 128}});
	checkGain(mixer.output(384), [](size_t frame) { return 1.0 + gain(frame < 128 ? -6.0 : -12.0); });
	mixer.set({{"sends", {{{"send", 1}, {"on", false}}}}});
	run(mixer.client, "audio.render", {{"frames", 64}});
	mixer.set({{"sends", {{{"send", 1}, {"on", true}}}}});
	run(mixer.client, "audio.render", {{"frames", 64}});
	const std::vector<float> output = mixer.output(512);
	for (size_t frame = 384; frame < 448; ++frame)
	{
		const double sendGain = gain(-12.0) * (1.0 - (static_cast<double>(frame - 383) / 64.0));
		CHECK(std::abs(output[frame] - (sine()[frame] * (1.0 + sendGain))) < 1e-6);
	}
	for (size_t frame = 448; frame < 512; ++frame)
	{
		const double sendGain = gain(-12.0) * (static_cast<double>(frame - 447) / 64.0);
		CHECK(std::abs(output[frame] - (sine()[frame] * (1.0 + sendGain))) < 1e-6);
	}
}

TEST_CASE("automated sends glide out and back when their channel is soloed out", "[integration][send-automation]")
{
	const std::string type = GENERATE("sendLevel", "sendOn", "sendPreFader");
	const bool pre = GENERATE(false, true);
	Sends mixer;
	run(mixer.client, "audio.setDevice",
		{{"blockSize", 64}, {"inputChannels", 2}, {"outputChannels", 4}, {"captureSeconds", 1},
			{"input", {{"processor", "sine"}, {"parameters", {{"Frequency", 441.0}, {"Level", 0.5}}}}}});
	const Json wet =
		run(mixer.client, "bus.add", {{"direction", "output"}, {"ports", {"Output 3", "Output 4"}}}).at("bus").at("id");
	run(mixer.client, "channel.set", {{"channel", mixer.effect}, {"output", wet}, {"soloDefeat", true}});
	const ObjectId other = channelOf(run(mixer.client, "track.add", {{"type", "audio"}}));
	mixer.set(
		{{"sends", {{{"send", 1}, {"destination", mixer.effect}, {"on", true}, {"level", -12.0}, {"preFader", pre}}}}});
	const Json lane =
		run(mixer.client, "automationLane.add", {{"track", mixer.trackId}, {"target", {{"type", type}, {"number", 1}}}})
			.at("lane")
			.at("id");
	double value = -12.0;
	if (type == "sendOn")
		value = 1.0;
	if (type == "sendPreFader")
		value = pre ? 1.0 : 0.0;
	run(mixer.client, "automationPoint.add", {{"lane", lane}, {"points", {{{"position", 0}, {"value", value}}}}});
	run(mixer.client, "transport.play");
	run(mixer.client, "audio.render", {{"frames", 128}});
	run(mixer.client, "channel.set", {{"channel", other}, {"solo", true}});
	run(mixer.client, "audio.render", {{"frames", 64}});
	run(mixer.client, "channel.set", {{"channel", other}, {"solo", false}});
	run(mixer.client, "audio.render", {{"frames", 64}});
	const std::vector<float> output =
		run(mixer.client, "audio.capture", {{"channel", 2}, {"start", 0}, {"frames", 256}})
			.at("samples")
			.get<std::vector<float>>();
	checkGain(output,
		[](size_t frame)
		{
			double gate = 1.0;
			if (frame >= 128 && frame < 192)
				gate = 1.0 - (static_cast<double>(frame - 127) / 64.0);
			if (frame >= 192)
				gate = static_cast<double>(frame - 191) / 64.0;
			return gain(-12.0) * gate;
		});
}

namespace
{

	// The strips whose pre-fader tap mute automation mutes: a stereo channel's; that of a channel with a plugin slot,
	// whose fader runs in a node of its own (StripPart::Fader); and a mono channel's, whose panner places it on the
	// stereo output.
	enum class Strip : uint8_t
	{
		Stereo,
		Slot,
		Mono,
	};

	const char* name(Strip strip)
	{
		if (strip == Strip::Slot)
			return "with a plugin slot";
		return strip == Strip::Mono ? "mono" : "stereo";
	}

	// The main output while the track, a channel of that strip, plays from the start, after setUp.
	std::vector<float> played(int blockSize, Strip strip, const std::function<void(Sends&)>& setUp, int64_t frames)
	{
		Sends mixer(blockSize, strip == Strip::Mono ? "mono" : "");
		if (strip == Strip::Slot)
		{
			const Json slot =
				run(mixer.client, "plugin.insert", {{"channel", mixer.track}, {"plugin", "builtin:gainPan"}})
					.at("slot")
					.at("id");
			gnubase::test::waitForPlugin(mixer.client, slot);
		}
		setUp(mixer);
		run(mixer.client, "transport.play");
		run(mixer.client, "audio.render", {{"frames", frames}});
		return mixer.output(frames);
	}

	// A pre-fader send at -6 dB to the effect channel.
	void sendPreFader(Sends& mixer)
	{
		mixer.set({{"sends",
			{{{"send", 1}, {"destination", mixer.effect}, {"on", true}, {"level", -6.0}, {"preFader", true}}}}});
	}

	// Mute automation of the track: the points' positions in samples, with their values.
	void automateMute(Sends& mixer, const std::vector<std::pair<int64_t, double>>& points)
	{
		const ObjectId lane =
			run(mixer.client, "automationLane.add", {{"track", mixer.trackId}, {"target", {{"type", "mute"}}}})
				.at("lane")
				.at("id")
				.get<ObjectId>();
		Json items = Json::array();
		for (const auto& [position, value] : points)
			items.push_back({{"position", ticks(position)}, {"value", value}});
		run(mixer.client, "automationPoint.add", {{"lane", lane}, {"points", items}});
	}
}

TEST_CASE("channel.set sets a channel's sends, refuses what can't be a destination and undoes", "[unit]")
{
	Engine engine;
	Client client(engine);
	const ObjectId audio = channelOf(run(client, "track.add", {{"type", "audio"}}));
	const ObjectId effect = channelOf(run(client, "track.add", {{"type", "effect"}}));
	const ObjectId group = channelOf(run(client, "track.add", {{"type", "group"}}));
	const ObjectId midi = channelOf(run(client, "track.add", {{"type", "midi"}}));
	const ObjectId folder = channelOf(run(client, "track.add", {{"type", "folder"}, {"groupChannel", true}}));

	// Sixteen sends, off and without a destination; MIDI channels have none.
	const Json fresh = channel(client, audio).at("sends");
	REQUIRE(fresh.size() == 16);
	CHECK(fresh[0] == toJson(Send{}));
	CHECK(channel(client, midi).at("sends") == Json::array());

	// Each send changes only what it has.
	const Json set = run(client, "channel.set",
		sends(audio,
			{{{"send", 1}, {"destination", effect}, {"on", true}, {"level", -6.0}},
				{{"send", 16}, {"destination", group}, {"preFader", true}}}))
						 .at("channel")
						 .at("sends");
	CHECK(set[0] == toJson(Send{effect, true, -6.0, false}));
	CHECK(set[15] == toJson(Send{group, false, 0.0, true}));
	run(client, "channel.set", sends(audio, {{{"send", 1}, {"level", -12.0}}}));
	CHECK(channel(client, audio).at("sends")[0].at("destination") == effect);
	CHECK(channel(client, audio).at("sends")[0].at("level") == -12.0);
	// A folder's group channel takes sends too; the level stops at the fader's ends.
	run(client, "channel.set", sends(audio, {{{"send", 2}, {"destination", folder}, {"level", 20.0}}}));
	CHECK(channel(client, audio).at("sends")[1].at("level") == 6.0);
	run(client, "channel.set", sends(audio, {{{"send", 2}, {"level", -300.0}}}));
	CHECK(channel(client, audio).at("sends")[1].at("level") == -144.0);

	CHECK_THAT(reject(client, "channel.set", sends(audio, {{{"send", 17}}})), ContainsSubstring("send"));
	CHECK_THAT(reject(client, "channel.set", sends(audio, {{{"send", 0}}})), ContainsSubstring("send"));
	CHECK_THAT(reject(client, "channel.set", sends(midi, {{{"send", 1}, {"on", true}}})), ContainsSubstring("MIDI"));
	CHECK_THAT(reject(client, "channel.set", sends(effect, {{{"send", 1}, {"destination", audio}}})),
		ContainsSubstring("group or effect"));
	const ObjectId output = run(client, "project.get").at("busses")[1].at("id").get<ObjectId>();
	CHECK_THAT(reject(client, "channel.set", sends(audio, {{{"send", 1}, {"destination", output}}})),
		ContainsSubstring("group or effect"));
	CHECK_THAT(reject(client, "channel.set", sends(effect, {{{"send", 1}, {"destination", effect}}})),
		ContainsSubstring("loop"));

	// Undo takes the last change back.
	run(client, "history.undo");
	CHECK(channel(client, audio).at("sends")[1].at("level") == 6.0);
}

TEST_CASE("outputs and sends never close a loop, through nested groups and effect channels", "[unit]")
{
	Engine engine;
	Client client(engine);
	const ObjectId first = channelOf(run(client, "track.add", {{"type", "group"}}));
	const ObjectId second = channelOf(run(client, "track.add", {{"type", "group"}}));
	const ObjectId effect = channelOf(run(client, "track.add", {{"type", "effect"}}));
	const ObjectId other = channelOf(run(client, "track.add", {{"type", "effect"}}));

	// Nested groups: first plays into second, which sends to the effect channel, which sends to the other one.
	run(client, "channel.set", {{"channel", first}, {"output", second}});
	run(client, "channel.set", sends(second, {{{"send", 1}, {"destination", effect}}}));
	run(client, "channel.set", sends(effect, {{{"send", 1}, {"destination", other}}}));

	// Back to any of them through an output or a send, on or off, would be a loop.
	CHECK_THAT(reject(client, "channel.set", {{"channel", second}, {"output", first}}), ContainsSubstring("loop"));
	CHECK_THAT(reject(client, "channel.set", sends(second, {{{"send", 2}, {"destination", first}}})),
		ContainsSubstring("loop"));
	CHECK_THAT(reject(client, "channel.set", sends(other, {{{"send", 1}, {"destination", first}}})),
		ContainsSubstring("loop"));
	CHECK_THAT(reject(client, "channel.set", sends(other, {{{"send", 1}, {"destination", effect}}})),
		ContainsSubstring("loop"));
	CHECK_THAT(reject(client, "channel.set", {{"channel", other}, {"output", first}}), ContainsSubstring("loop"));
	// Elsewhere is fine: the other effect channel into the first group's sibling, a send skipping a step.
	run(client, "channel.set", sends(first, {{{"send", 1}, {"destination", other}}}));

	// The processing graph has a node per send with a destination, and no cycle.
	const Json graph = run(client, "graph.get");
	size_t count = 0;
	for (const Json& node : graph.at("nodes"))
		count += node.at("kind") == "send" ? 1 : 0;
	CHECK(count == 3);
	CHECK(graph.at("order").size() == graph.at("nodes").size());
}

TEST_CASE("an audio track's input takes output busses, group and effect channels, but never in a loop", "[unit]")
{
	Engine engine;
	Client client(engine);
	const Json busses = run(client, "project.get").at("busses");
	const ObjectId in = busses[0].at("id").get<ObjectId>();
	const ObjectId out = busses[1].at("id").get<ObjectId>();
	const ObjectId audio = channelOf(run(client, "track.add", {{"type", "audio"}}));
	const ObjectId other = channelOf(run(client, "track.add", {{"type", "audio"}}));
	const ObjectId group = channelOf(run(client, "track.add", {{"type", "group"}}));
	const ObjectId effect = channelOf(run(client, "track.add", {{"type", "effect"}}));
	const ObjectId folder = channelOf(run(client, "track.add", {{"type", "folder"}, {"groupChannel", true}}));

	// An audio track records what an input bus brings in, and what an output bus, a group or an effect channel plays
	// (reference manual pp. 472-473), a folder's group channel too.
	for (const ObjectId source : {in, out, group, effect, folder})
	{
		run(client, "channel.set", {{"channel", audio}, {"output", 0}, {"input", source}});
		CHECK(channel(client, audio).at("input") == source);
	}
	// Only audio tracks have an input, and only those sources can be one.
	CHECK_THAT(reject(client, "channel.set", {{"channel", group}, {"input", out}}), ContainsSubstring("input"));
	CHECK_THAT(reject(client, "channel.set", {{"channel", audio}, {"input", other}}), ContainsSubstring("input"));
	run(client, "channel.set", {{"channel", audio}, {"input", 0}});
	CHECK(channel(client, audio).at("input") == 0);

	// A track that plays into the group can't record it: its audio would come back to it.
	run(client, "channel.set", {{"channel", audio}, {"output", group}});
	CHECK_THAT(reject(client, "channel.set", {{"channel", audio}, {"input", group}}), ContainsSubstring("loop"));
	// So it can't record the main mix it plays into, either.
	run(client, "channel.set", {{"channel", audio}, {"output", out}});
	CHECK_THAT(reject(client, "channel.set", {{"channel", audio}, {"input", out}}), ContainsSubstring("loop"));
	// And a track that records the group can't play into it, which the reverse of the same loop catches.
	run(client, "channel.set", {{"channel", audio}, {"input", group}});
	CHECK_THAT(reject(client, "channel.set", {{"channel", audio}, {"output", group}}), ContainsSubstring("loop"));
	// Through another channel: the group plays into the effect channel, so the track can't record that.
	run(client, "channel.set", {{"channel", audio}, {"input", 0}, {"output", group}});
	run(client, "channel.set", sends(group, {{{"send", 1}, {"destination", effect}}}));
	CHECK_THAT(reject(client, "channel.set", {{"channel", audio}, {"input", effect}}), ContainsSubstring("loop"));
	// A track that plays into an output bus can't record it: the bus's audio holds the track's own.
	const ObjectId spare = run(client, "bus.add", {{"direction", "output"}}).at("bus").at("id").get<ObjectId>();
	run(client, "channel.set", {{"channel", audio}, {"output", spare}});
	CHECK_THAT(reject(client, "channel.set", {{"channel", audio}, {"input", spare}}), ContainsSubstring("loop"));
	// Nor can one that records it play into it.
	run(client, "channel.set", {{"channel", audio}, {"output", out}});
	run(client, "channel.set", {{"channel", audio}, {"input", spare}});
	CHECK_THAT(reject(client, "channel.set", {{"channel", audio}, {"output", spare}}), ContainsSubstring("loop"));

	// The group's audio reaches the track's channel, after the group's fader, and the order has the group first.
	run(client, "channel.set", {{"channel", audio}, {"input", group}, {"output", out}});
	const Json graph = run(client, "graph.get");
	const size_t count = graph.at("nodes").size();
	size_t groupNode = count;
	size_t trackNode = count;
	for (size_t index = 0; index < count; ++index)
	{
		const Json& node = graph.at("nodes")[index];
		if (node.at("object") == group && node.at("kind") == "channel")
			groupNode = index;
		if (node.at("object") == audio && node.at("kind") == "channel")
			trackNode = index;
	}
	REQUIRE(groupNode < count);
	REQUIRE(trackNode < count);
	const std::vector<int> inputs = graph.at("nodes")[trackNode].at("audioInputs").get<std::vector<int>>();
	CHECK(std::find(inputs.begin(), inputs.end(), static_cast<int>(groupNode)) != inputs.end());
	const std::vector<int> order = graph.at("order").get<std::vector<int>>();
	CHECK(std::find(order.begin(), order.end(), static_cast<int>(groupNode)) <
		std::find(order.begin(), order.end(), static_cast<int>(trackNode)));
	CHECK(order.size() == count);
}

TEST_CASE("routingReach holds what routingLoops says for every channel and bus", "[unit]")
{
	Engine engine;
	Client client(engine);
	// Every kind of edge the walk follows: sends, direct routes, an input from an output bus, a bus with a child, an
	// insert whose side-chain source is a group, and the MIDI sends of an instrument track.
	const Json busses = run(client, "project.get").at("busses");
	const ObjectId out = busses[1].at("id").get<ObjectId>();
	const ObjectId spare = run(client, "bus.add", {{"direction", "output"}, {"name", "Surround"}, {"format", "5.1"}})
							   .at("bus")
							   .at("id")
							   .get<ObjectId>();
	run(client, "bus.add", {{"parent", spare}, {"name", "Pair"}, {"format", "stereo"}});
	const ObjectId audio = channelOf(run(client, "track.add", {{"type", "audio"}}));
	const ObjectId group = channelOf(run(client, "track.add", {{"type", "group"}}));
	const ObjectId other = channelOf(run(client, "track.add", {{"type", "group"}}));
	const ObjectId effect = channelOf(run(client, "track.add", {{"type", "effect"}, {"format", "5.1"}}));
	const ObjectId host = channelOf(run(client, "track.add", {{"type", "instrument"}}));
	const ObjectId player = channelOf(run(client, "track.add", {{"type", "instrument"}}));
	run(client, "channel.set", {{"channel", host}, {"instrument", "testSynth"}});
	run(client, "channel.set", {{"channel", player}, {"instrument", "testSynth"}});
	const ObjectId slot = run(client, "plugin.insert", {{"channel", host}, {"plugin", "builtin:gainPan"}})
							  .at("slot")
							  .at("id")
							  .get<ObjectId>();
	const Json route = {{"routes", {{{"slot", 2}, {"destination", spare}}}}};
	run(client, "channel.set", {{"channel", audio}, {"output", 0}, {"input", spare}});
	run(client, "channel.set", {{"channel", group}, {"output", slot}});
	run(client, "channel.set", sends(group, {{{"send", 1}, {"destination", other}}}));
	run(client, "channel.set", {{"channel", other}, {"output", effect}, {"directRouting", route}});
	run(client, "channel.set", {{"channel", effect}, {"output", spare}});
	run(client, "channel.set",
		{{"channel", host}, {"output", out},
			{"midiSends", {{"slots", Json::array({{{"effect", "transformer"}, {"output", player}}})}}}});

	// The group reaches the host's insert's side-chain input, which its events leave alone: the player plays the host's
	// MIDI and takes the group's audio as a send's destination, as channel.set does.
	const Project project = projectFromJson(run(client, "project.get"));
	REQUIRE(!routingLoops(project, player, group));
	CHECK(routingReach(project, player).upstream.count(group) == 0);
	// The group's audio does reach the host itself, at that input.
	CHECK(routingLoops(project, host, group));
	CHECK(routingReach(project, host).upstream.count(group) == 1);

	// Both of a channel's or a bus's sets hold what routingLoops says of every other one.
	std::vector<ObjectId> objects;
	objects.reserve(project.channels.size() + project.busses.size());
	for (const auto& each : project.channels)
		objects.push_back(each.first);
	for (const Bus& bus : project.busses)
		objects.push_back(bus.id);
	REQUIRE(objects.size() > 8);
	for (const ObjectId id : objects)
	{
		const RoutingReach reach = routingReach(project, id);
		for (const ObjectId object : objects)
		{
			INFO(id << " and " << object);
			CHECK((reach.downstream.count(object) != 0) == routingLoops(project, object, id));
			CHECK((reach.upstream.count(object) != 0) == routingLoops(project, id, object));
		}
	}
}

TEST_CASE("an audio track that monitors a group channel plays what the group plays", "[integration]")
{
	// The sine through a track that plays into a group channel, which goes to a spare output bus, and a track that
	// records the group: the main mix holds what it plays. Reference manual pp. 472-473.
	const auto render = [](bool monitor, int64_t frames)
	{
		Engine engine;
		Client client(engine);
		run(client, "audio.setDevice",
			{{"blockSize", 64}, {"inputChannels", 2}, {"outputChannels", 2}, {"captureSeconds", 1},
				{"input", {{"processor", "sine"}, {"parameters", {{"Frequency", 441.0}, {"Level", 0.5}}}}}});
		const ObjectId spare = run(client, "bus.add", {{"direction", "output"}}).at("bus").at("id").get<ObjectId>();
		const ObjectId source = channelOf(run(client, "track.add", {{"type", "audio"}}));
		const ObjectId group = channelOf(run(client, "track.add", {{"type", "group"}}));
		const ObjectId recorder = channelOf(run(client, "track.add", {{"type", "audio"}}));
		run(client, "channel.set", {{"channel", source}, {"monitor", true}, {"output", group}});
		run(client, "channel.set", {{"channel", group}, {"output", spare}});
		run(client, "channel.set", {{"channel", recorder}, {"input", group}, {"monitor", monitor}});
		run(client, "transport.play");
		run(client, "audio.render", {{"frames", frames}});
		return run(client, "audio.capture", {{"channel", 0}, {"start", 0}, {"frames", frames}})
			.at("samples")
			.get<std::vector<float>>();
	};

	// Both strips glide their input in over the first block; after that the track plays the group's audio as it is.
	const std::vector<float> played = render(true, 1000);
	const std::vector<float>& mono = sine();
	size_t wrong = 0;
	size_t first = 0;
	for (size_t i = 2 * size_t{64}; i < played.size(); ++i)
		if (std::abs(played[i] - mono[i]) > 1e-6 && wrong++ == 0)
			first = i;
	INFO(wrong << " wrong frames, the first at " << first << ": " << played[first] << " instead of " << mono[first]);
	CHECK(wrong == 0);
	// Not monitoring it, the track plays nothing of the group, as it plays nothing of an input bus.
	const std::vector<float> unmonitored = render(false, 1000);
	CHECK(std::none_of(unmonitored.begin(), unmonitored.end(), [](float sample) { return sample != 0.0f; }));
}

TEST_CASE("a send's destination track going clears it; duplicates send to the copies of their destinations", "[unit]")
{
	Engine engine;
	Client client(engine);
	const ObjectId audio = channelOf(run(client, "track.add", {{"type", "audio"}}));
	const Json effectTrack = run(client, "track.add", {{"type", "effect"}});
	const ObjectId effect = channelOf(effectTrack);
	const Json folder = run(client, "track.add", {{"type", "folder"}, {"groupChannel", true}});
	const ObjectId inside =
		channelOf(run(client, "track.add", {{"type", "audio"}, {"parent", folder.at("track").at("id")}}));
	run(client, "channel.set", sends(audio, {{{"send", 1}, {"destination", effect}, {"on", true}}}));
	run(client, "channel.set", sends(inside, {{{"send", 1}, {"destination", channelOf(folder)}}}));

	// A copy of the folder: the track inside sends to the copy's group channel.
	const Json copy = run(client, "track.duplicate", {{"track", folder.at("track").at("id")}}).at("track");
	const Json project = run(client, "project.get");
	ObjectId copiedInside = 0;
	for (const Json& track : project.at("tracks"))
		if (track.at("parent") == copy.at("id"))
			copiedInside = track.at("channel").get<ObjectId>();
	REQUIRE(copiedInside != 0);
	CHECK(channel(client, copiedInside).at("sends")[0].at("destination") == copy.at("channel"));

	run(client, "track.remove", {{"track", effectTrack.at("track").at("id")}});
	CHECK(channel(client, audio).at("sends")[0].at("destination") == 0);
	CHECK(channel(client, audio).at("sends")[0].at("on") == true);
	run(client, "track.set", {{"track", folder.at("track").at("id")}, {"groupChannel", false}});
	CHECK(channel(client, inside).at("sends")[0].at("destination") == 0);
	run(client, "history.undo");
	run(client, "history.undo");
	CHECK(channel(client, audio).at("sends")[0].at("destination") == effect);
}

TEST_CASE("send nodes take a channel's output after its fader, or before it from its strip", "[unit]")
{
	Engine engine;
	Client client(engine);
	const ObjectId audio = channelOf(run(client, "track.add", {{"type", "audio"}}));
	const ObjectId effect = channelOf(run(client, "track.add", {{"type", "effect"}}));
	run(client, "channel.set",
		sends(audio,
			{{{"send", 1}, {"destination", effect}}, {{"send", 2}, {"destination", effect}, {"preFader", true}}}));

	const Json graph = run(client, "graph.get");
	const Json& nodes = graph.at("nodes");
	REQUIRE(nodes.size() == 6); // in, out, the track's channel, the effect channel, two sends
	CHECK(nodes[4].at("kind") == "send");
	CHECK(nodes[4].at("object") == audio);
	CHECK(nodes[4].at("audioInputs") == Json::array());
	CHECK(nodes[4].at("eventInputs") == Json::array({2}));
	CHECK(nodes[5].at("audioInputs") == Json::array());
	CHECK(nodes[5].at("eventInputs") == Json::array({2})); // only after the channel, which hands it the audio
	CHECK(nodes[3].at("audioInputs") == Json::array({4, 5}));
	CHECK(nodes[1].at("audioInputs") == Json::array({2, 3}));
	CHECK(graph.at("order") == Json::array({0, 2, 4, 5, 3, 1}));
}

TEST_CASE(
	"sends add a share of a channel to an effect channel, after or before its fader and its mute", "[integration]")
{
	// A post-fader send at -6 dB: the effect channel adds the channel's output at -6 dB.
	Sends post;
	post.set(
		{{"volume", -20.0}, {"sends", {{{"send", 1}, {"destination", post.effect}, {"on", true}, {"level", -6.0}}}}});
	run(post.client, "audio.render", {{"frames", 1000}});
	checkGain(post.output(1000), gain(-20.0) * (1.0 + gain(-6.0)));

	// Before the fader the send doesn't follow it.
	Sends pre;
	pre.set({{"volume", -20.0},
		{"sends", {{{"send", 1}, {"destination", pre.effect}, {"on", true}, {"level", -6.0}, {"preFader", true}}}}});
	run(pre.client, "audio.render", {{"frames", 1000}});
	checkGain(pre.output(1000), gain(-20.0) + gain(-6.0));

	// Muted, only the pre-fader send plays; an effect channel's fader scales what reaches it.
	Sends muted;
	muted.set({{"mute", true},
		{"sends",
			{{{"send", 1}, {"destination", muted.effect}, {"on", true}, {"level", -6.0}, {"preFader", true}},
				{{"send", 2}, {"destination", muted.effect}, {"on", true}}}}});
	run(muted.client, "channel.set", {{"channel", muted.effect}, {"volume", -6.0}});
	run(muted.client, "audio.render", {{"frames", 1000}});
	checkGain(muted.output(1000), gain(-12.0));

	// A send that is off adds nothing, a second one to the same destination adds as much again.
	Sends two;
	two.set({{"sends",
		{{{"send", 1}, {"destination", two.effect}}, {{"send", 2}, {"destination", two.effect}, {"on", true}},
			{{"send", 3}, {"destination", two.effect}, {"on", true}}}}});
	run(two.client, "audio.render", {{"frames", 1000}});
	checkGain(two.output(1000), 3.0);
}

TEST_CASE("a send switched on or set to another level glides there over a block", "[integration]")
{
	Sends mixer;
	mixer.set({{"sends", {{{"send", 1}, {"destination", mixer.effect}, {"level", -6.0}}}}});
	run(mixer.client, "audio.render", {{"frames", 128}});
	mixer.set({{"sends", {{{"send", 1}, {"on", true}}}}});
	run(mixer.client, "audio.render", {{"frames", 128}});
	mixer.set({{"sends", {{{"send", 1}, {"level", 0.0}}}}});
	run(mixer.client, "audio.render", {{"frames", 128}});
	const double half = gain(-6.0);
	checkGain(mixer.output(384),
		[half](size_t i)
		{
			const double x = std::min(1.0, static_cast<double>((i % 128) + 1) / 64.0); // through a block's glide
			if (i < 128)
				return 1.0;
			if (i < 256)
				return 1.0 + (half * x);
			return 1.0 + half + ((1.0 - half) * x);
		});
}

TEST_CASE("a send that is on glides out of its old destination and into a new one, and in from silence when it gets "
		  "one again",
	"[integration]")
{
	// A second effect channel at -6 dB tells the two destinations apart on the output.
	Sends mixer;
	const ObjectId other = channelOf(run(mixer.client, "track.add", {{"type", "effect"}}));
	run(mixer.client, "channel.set", {{"channel", other}, {"volume", -6.0}});
	mixer.set({{"sends", {{{"send", 1}, {"destination", mixer.effect}, {"on", true}, {"level", 0.0}}}}});
	run(mixer.client, "audio.render", {{"frames", 128}});
	mixer.set({{"sends", {{{"send", 1}, {"destination", other}}}}});
	run(mixer.client, "audio.render", {{"frames", 128}});
	mixer.set({{"sends", {{{"send", 1}, {"destination", 0}}}}});
	run(mixer.client, "audio.render", {{"frames", 128}});
	mixer.set({{"sends", {{{"send", 1}, {"destination", other}}}}});
	run(mixer.client, "audio.render", {{"frames", 128}});
	const double half = gain(-6.0);
	checkGain(mixer.output(512),
		[half](size_t i)
		{
			const double x = std::min(1.0, static_cast<double>((i % 128) + 1) / 64.0); // through a block's glide
			if (i < 128)
				return 2.0;
			if (i < 256)
				return 1.0 + (1.0 - x) + (half * x);
			if (i < 384)
				return 1.0 + (half * (1.0 - x));
			return 1.0 + (half * x);
		});
}

TEST_CASE("a send gliding out of a destination that now plays into its channel stops at once", "[integration]")
{
	// No block between the changes: the send to the other effect channel would still glide out of it.
	Sends mixer;
	const ObjectId other = channelOf(run(mixer.client, "track.add", {{"type", "effect"}}));
	run(mixer.client, "channel.set", sends(mixer.effect, {{{"send", 1}, {"destination", other}, {"on", true}}}));
	run(mixer.client, "audio.render", {{"frames", 128}});
	run(mixer.client, "channel.set", sends(mixer.effect, {{{"send", 1}, {"destination", 0}}}));
	run(mixer.client, "channel.set", {{"channel", other}, {"output", mixer.effect}});
	mixer.set({{"output", other}});
	run(mixer.client, "audio.render", {{"frames", 128}});
	checkGain(mixer.output(256), 1.0); // the track alone, then through both effect channels
}

TEST_CASE("soloing a channel keeps the effect channels it sends to heard", "[integration]")
{
	Sends mixer;
	const ObjectId other = channelOf(run(mixer.client, "track.add", {{"type", "audio"}}));
	mixer.set({{"solo", true}, {"sends", {{{"send", 1}, {"destination", mixer.effect}, {"on", true}}}}});
	// The other track, which monitors the same input, and its pre-fader send stay silent while it isn't heard.
	run(mixer.client, "channel.set",
		{{"channel", other}, {"monitor", true},
			{"sends", {{{"send", 1}, {"destination", mixer.effect}, {"on", true}, {"preFader", true}}}}});
	run(mixer.client, "audio.render", {{"frames", 1000}});
	checkGain(mixer.output(1000), 2.0);
}

TEST_CASE("a lower maximum brings send levels above it down, and one undo takes them back up", "[unit]")
{
	Engine engine;
	Client client(engine);
	const ObjectId audio = channelOf(run(client, "track.add", {{"type", "audio"}}));
	const ObjectId effect = channelOf(run(client, "track.add", {{"type", "effect"}}));
	run(client, "project.set", {{"maxVolume", 12.0}});
	run(client, "channel.set",
		sends(audio, {{{"send", 1}, {"destination", effect}, {"level", 12.0}}, {{"send", 2}, {"level", -3.0}}}));
	CHECK(channel(client, audio).at("sends")[0].at("level") == 12.0);

	run(client, "project.set", {{"maxVolume", 6.0}});
	CHECK(channel(client, audio).at("sends")[0].at("level") == 6.0);
	CHECK(channel(client, audio).at("sends")[1].at("level") == -3.0);

	run(client, "history.undo");
	CHECK(run(client, "project.get").at("maxVolume") == 12.0);
	CHECK(channel(client, audio).at("sends")[0].at("level") == 12.0);
}

TEST_CASE("outputs go to effect channels too, but never in a loop", "[integration]")
{
	Sends mixer;
	const ObjectId other = channelOf(run(mixer.client, "track.add", {{"type", "effect"}}));
	// The track plays only through the effect channel, which passes it on to the main output.
	mixer.set({{"output", mixer.effect}});
	CHECK(channel(mixer.client, mixer.track).at("output") == mixer.effect);
	run(mixer.client, "audio.render", {{"frames", 1000}});
	checkGain(mixer.output(1000), 1.0);

	// An effect channel that plays into another one can't be sent to from it, and an audio channel is no output.
	run(mixer.client, "channel.set", {{"channel", mixer.effect}, {"output", other}});
	CHECK_THAT(reject(mixer.client, "channel.set", sends(other, {{{"send", 1}, {"destination", mixer.effect}}})),
		ContainsSubstring("loop"));
	CHECK_THAT(reject(mixer.client, "channel.set", {{"channel", other}, {"output", mixer.track}}),
		ContainsSubstring("output must be"));
}

TEST_CASE("Mute Pre-Send when Mute: the user setting mutes pre-fader sends with their channel", "[integration]")
{
	Sends mixer;
	run(mixer.client, "settings.set", {{"key", "audio.mutePreSends"}, {"value", true}});
	mixer.set({{"mute", true},
		{"sends", {{{"send", 1}, {"destination", mixer.effect}, {"on", true}, {"level", -6.0}, {"preFader", true}}}}});
	run(mixer.client, "audio.render", {{"frames", 1000}});
	checkGain(mixer.output(1000), 0.0);

	// Unmuted, the pre-fader send plays again.
	Sends unmuted;
	run(unmuted.client, "settings.set", {{"key", "audio.mutePreSends"}, {"value", true}});
	unmuted.set({{"sends",
		{{{"send", 1}, {"destination", unmuted.effect}, {"on", true}, {"level", -6.0}, {"preFader", true}}}}});
	run(unmuted.client, "audio.render", {{"frames", 1000}});
	checkGain(unmuted.output(1000), 1.0 + gain(-6.0));
}

TEST_CASE("Mute Pre-Send when Mute: mute automation mutes pre-fader sends from its sample on", "[integration]")
{
	const int blockSize = GENERATE(64, 100);
	const bool mutePreSends = GENERATE(true, false);
	const Strip strip = GENERATE(Strip::Stereo, Strip::Slot, Strip::Mono);
	INFO("block size " << blockSize << ", " << name(strip) << (mutePreSends ? ", Mute Pre-Send when Mute" : ""));
	const std::vector<float> output = played(
		blockSize, strip,
		[mutePreSends](Sends& mixer)
		{
			run(mixer.client, "settings.set", {{"key", "audio.mutePreSends"}, {"value", mutePreSends}});
			sendPreFader(mixer);
			automateMute(mixer, {{0, 0.0}, {1000, 1.0}, {3000, 0.0}});
		},
		4000);

	// The track alone, as it plays its input, and with its send.
	const std::vector<float> alone = played(blockSize, strip, [](Sends&) {}, 4000);
	const std::vector<float> sent = played(blockSize, strip, sendPreFader, 4000);

	// Mute glides over 5 ms (240 frames) from the point's sample on; with the setting, the pre-fader send with it.
	const auto audible = [](size_t position)
	{
		if (position < 1000)
			return 1.0;
		if (position < 3000)
			return std::max(0.0, 1.0 - (static_cast<double>(position - 1000) / 240.0));
		return std::min(1.0, static_cast<double>(position - 3000) / 240.0);
	};
	size_t wrong = 0;
	size_t first = 0;
	for (size_t i = 0; i < output.size(); ++i)
	{
		const double send = sent[i] - alone[i];
		const double expected = (alone[i] * audible(i)) + (send * (mutePreSends ? audible(i) : 1.0));
		if (std::abs(output[i] - expected) > 1e-6 && wrong++ == 0)
			first = i;
	}
	INFO(wrong << " wrong frames, the first at " << first);
	CHECK(wrong == 0);
}

TEST_CASE(
	"Mute Pre-Send when Mute switched on or off for a muted channel glides its pre-fader sends there", "[integration]")
{
	const int blockSize = GENERATE(64, 100);
	INFO("block size " << blockSize);
	const auto block = static_cast<int64_t>(blockSize);
	Sends mixer(blockSize);
	mixer.set({{"mute", true}});
	sendPreFader(mixer);
	run(mixer.client, "transport.play");
	run(mixer.client, "audio.render", {{"frames", 2 * block}});
	run(mixer.client, "settings.set", {{"key", "audio.mutePreSends"}, {"value", true}});
	run(mixer.client, "audio.render", {{"frames", 2 * block}});
	run(mixer.client, "settings.set", {{"key", "audio.mutePreSends"}, {"value", false}});
	run(mixer.client, "audio.render", {{"frames", 2 * block}});
	const std::vector<float> output = mixer.output(6 * block);

	// The track's input, as it passes it on alone. Only the send's gain glides, out over the first block of the new
	// graph and in again over the first block of the next one, as on a channel the mute button doesn't mute.
	const std::vector<float> input = played(blockSize, Strip::Stereo, [](Sends&) {}, 6 * block);
	const double half = gain(-6.0);
	const auto expected = [half, block](size_t i)
	{
		const auto frame = static_cast<int64_t>(i);
		const double x = static_cast<double>((frame % block) + 1) / static_cast<double>(block);
		switch (frame / block)
		{
		case 2:
			return half * (1.0 - x);
		case 3:
			return 0.0;
		case 4:
			return half * x;
		default:
			return half;
		}
	};
	size_t wrong = 0;
	size_t first = 0;
	for (size_t i = 0; i < output.size(); ++i)
		if (std::abs(output[i] - (input[i] * expected(i))) > 1e-6 && wrong++ == 0)
			first = i;
	INFO(wrong << " wrong frames, the first at " << first << ": " << output[first] << " instead of "
			   << input[first] * expected(first));
	CHECK(wrong == 0);
	CHECK(std::any_of(input.begin(), input.end(), [](float sample) { return sample != 0.0f; }));
}

TEST_CASE("Mute Pre-Send when Mute switched on or off under mute automation glides the pre-fader sends there",
	"[integration]")
{
	const int blockSize = GENERATE(64, 100);
	INFO("block size " << blockSize);
	const auto block = static_cast<int64_t>(blockSize);
	Sends mixer(blockSize);
	sendPreFader(mixer);
	automateMute(mixer, {{0, 1.0}});
	run(mixer.client, "transport.play");
	// Muted by then, its 5 ms glide (240 frames) over.
	run(mixer.client, "audio.render", {{"frames", 6 * block}});
	run(mixer.client, "settings.set", {{"key", "audio.mutePreSends"}, {"value", true}});
	run(mixer.client, "audio.render", {{"frames", 2 * block}});
	run(mixer.client, "settings.set", {{"key", "audio.mutePreSends"}, {"value", false}});
	run(mixer.client, "audio.render", {{"frames", 2 * block}});
	const std::vector<float> output = mixer.output(10 * block);

	// The track's input, as it passes it on alone. The send glides out over the first block of the new graph, and in
	// again over the first block of the next one.
	const std::vector<float> input = played(blockSize, Strip::Stereo, [](Sends&) {}, 10 * block);
	const double half = gain(-6.0);
	const auto expected = [half, block](size_t i)
	{
		const auto frame = static_cast<int64_t>(i);
		const double x = static_cast<double>((frame % block) + 1) / static_cast<double>(block);
		switch (frame / block)
		{
		case 6:
			return half * (1.0 - x);
		case 7:
			return 0.0;
		case 8:
			return half * x;
		default:
			return half;
		}
	};
	size_t wrong = 0;
	size_t first = 0;
	for (auto i = static_cast<size_t>(6 * block); i < output.size(); ++i)
		if (std::abs(output[i] - (input[i] * expected(i))) > 1e-6 && wrong++ == 0)
			first = i;
	INFO(wrong << " wrong frames, the first at " << first << ": " << output[first] << " instead of "
			   << input[first] * expected(first));
	CHECK(wrong == 0);
}

TEST_CASE("Mute Pre-Send when Mute: a send that becomes pre-fader under mute automation stays silent", "[integration]")
{
	const int blockSize = GENERATE(64, 100);
	const bool added = GENERATE(false, true);
	INFO("block size " << blockSize << (added ? ", a new send" : ", a post-fader send switched to pre-fader"));
	const auto block = static_cast<int64_t>(blockSize);
	Sends mixer(blockSize);
	run(mixer.client, "settings.set", {{"key", "audio.mutePreSends"}, {"value", true}});
	if (!added)
		mixer.set({{"sends", {{{"send", 1}, {"destination", mixer.effect}, {"on", true}, {"level", -6.0}}}}});
	automateMute(mixer, {{0, 1.0}});
	run(mixer.client, "transport.play");
	// Muted by then, its 5 ms glide (240 frames) over; the channel had no pre-fader tap to mute.
	run(mixer.client, "audio.render", {{"frames", 6 * block}});
	sendPreFader(mixer);
	run(mixer.client, "audio.render", {{"frames", 2 * block}});
	const std::vector<float> output = mixer.output(8 * block);
	size_t wrong = 0;
	size_t first = 0;
	for (auto i = static_cast<size_t>(6 * block); i < output.size(); ++i)
		if (output[i] != 0.0f && wrong++ == 0)
			first = i;
	INFO(wrong << " frames not silent, the first at " << first << ": " << output[first]);
	CHECK(wrong == 0);
}

TEST_CASE("Mute Pre-Send when Mute: handing over between the mute button and mute automation lets no audio through",
	"[integration]")
{
	const int blockSize = GENERATE(64, 100);
	INFO("block size " << blockSize);
	const int64_t step = int64_t{4} * blockSize;
	Sends mixer(blockSize);
	run(mixer.client, "settings.set", {{"key", "audio.mutePreSends"}, {"value", true}});
	mixer.set({{"mute", true}});
	sendPreFader(mixer);
	run(mixer.client, "transport.play");
	run(mixer.client, "audio.render", {{"frames", step}});
	const ObjectId lane =
		run(mixer.client, "automationLane.add", {{"track", mixer.trackId}, {"target", {{"type", "mute"}}}})
			.at("lane")
			.at("id")
			.get<ObjectId>();
	run(mixer.client, "audio.render", {{"frames", step}});
	// The lane's first point takes over from the button, and without points the button mutes again.
	const Json point =
		run(mixer.client, "automationPoint.add", {{"lane", lane}, {"points", {{{"position", 0}, {"value", 1.0}}}}})
			.at("points")
			.at(0);
	run(mixer.client, "audio.render", {{"frames", step}});
	run(mixer.client, "automationPoint.remove", {{"lane", lane}, {"points", {point.at("id")}}});
	run(mixer.client, "audio.render", {{"frames", step}});
	// Reading off and on again.
	run(mixer.client, "automationPoint.add", {{"lane", lane}, {"points", {{{"position", 0}, {"value", 1.0}}}}});
	run(mixer.client, "audio.render", {{"frames", step}});
	run(mixer.client, "automationLane.set", {{"lane", lane}, {"read", false}});
	run(mixer.client, "audio.render", {{"frames", step}});
	run(mixer.client, "automationLane.set", {{"lane", lane}, {"read", true}});
	run(mixer.client, "audio.render", {{"frames", step}});
	// Unmuted, the channel and its send are heard.
	run(mixer.client, "automationLane.set", {{"lane", lane}, {"read", false}});
	mixer.set({{"mute", false}});
	run(mixer.client, "audio.render", {{"frames", step}});
	const std::vector<float> output = mixer.output(8 * step);
	REQUIRE(output.size() == static_cast<size_t>(8 * step));
	size_t wrong = 0;
	size_t first = 0;
	for (size_t i = 0; i < static_cast<size_t>(7 * step); ++i)
		if (output[i] != 0.0f && wrong++ == 0)
			first = i;
	INFO(wrong << " frames not silent, the first at " << first << ": " << output[first]);
	CHECK(wrong == 0);
	CHECK(std::any_of(output.begin() + (7 * step), output.end(), [](float sample) { return sample != 0.0f; }));
}

TEST_CASE("a send wider than its destination is converted like an output", "[integration]")
{
	// A stereo track's pre-fader send into a mono effect channel: L and R merge at -3.01 dB each, and the mono
	// channel is panned onto the stereo output at the center.
	Sends mixer;
	const ObjectId mono = channelOf(run(mixer.client, "track.add", {{"type", "effect"}, {"format", "mono"}}));
	mixer.set({{"output", 0}, {"sends", {{{"send", 1}, {"destination", mono}, {"on", true}, {"preFader", true}}}}});
	const Json graph = run(mixer.client, "graph.get");
	const auto send = std::find_if(
		graph.at("nodes").begin(), graph.at("nodes").end(), [](const Json& node) { return node.at("kind") == "send"; });
	REQUIRE(send != graph.at("nodes").end());
	CHECK(send->at("format") == "stereo");
	run(mixer.client, "audio.render", {{"frames", 1000}});
	// L and R at -3.01 dB (1/sqrt(2)) each, then the -3 dB pan law's center.
	checkGain(mixer.output(1000), 2.0 * std::sqrt(0.5) * gain(-3.0));
}

TEST_CASE("a new group or effect track for selected tracks takes their outputs or sends", "[unit]")
{
	Engine engine;
	Client client(engine);
	const Json first = run(client, "track.add", {{"type", "audio"}});
	const Json second = run(client, "track.add", {{"type", "audio"}});
	const Json midi = run(client, "track.add", {{"type", "midi"}});
	const ObjectId old = channelOf(run(client, "track.add", {{"type", "effect"}}));
	const Json ids = {first.at("track").at("id"), second.at("track").at("id")};

	// Group Track to Selected Tracks: both play into the new group; one undo takes it all back.
	const ObjectId group = channelOf(run(client, "track.add", {{"type", "group"}, {"tracks", ids}}));
	CHECK(channel(client, channelOf(first)).at("output") == group);
	CHECK(channel(client, channelOf(second)).at("output") == group);
	run(client, "history.undo");
	CHECK(channel(client, channelOf(first)).at("output") != group);

	// Effect Track to Selected Tracks: the first free send of each, on, after the fader, at the default send level.
	run(client, "settings.set", {{"key", "audio.defaultSendLevel"}, {"value", -10.0}});
	run(client, "channel.set", sends(channelOf(first), {{{"send", 1}, {"destination", old}}}));
	const ObjectId effect = channelOf(run(client, "track.add", {{"type", "effect"}, {"tracks", ids}}));
	const Json expected = toJson(Send{effect, true, -10.0, false});
	CHECK(channel(client, channelOf(first)).at("sends")[1] == expected);
	CHECK(channel(client, channelOf(second)).at("sends")[0] == expected);

	// Add Effect Track to Send: that send, whatever it had.
	const ObjectId third = channelOf(run(
		client, "track.add", {{"type", "effect"}, {"tracks", Json::array({first.at("track").at("id")})}, {"send", 1}}));
	CHECK(channel(client, channelOf(first)).at("sends")[0].at("destination") == third);

	// A track without an audio channel is left out, and the group is added all the same.
	const Json one = Json::array({midi.at("track").at("id")});
	CHECK(run(client, "track.add", {{"type", "group"}, {"tracks", one}}).at("track").at("type") == "group");
	CHECK_THAT(reject(client, "track.add", {{"type", "group"}, {"tracks", Json::array({999999})}}),
		ContainsSubstring("no track 999999"));
	CHECK_THAT(reject(client, "track.add", {{"type", "audio"}, {"tracks", ids}}), ContainsSubstring("take tracks"));
	CHECK_THAT(reject(client, "track.add", {{"type", "group"}, {"tracks", ids}, {"send", 1}}),
		ContainsSubstring("only effect tracks"));
	CHECK_THAT(
		reject(client, "track.add", {{"type", "effect"}, {"tracks", ids}, {"send", 17}}), ContainsSubstring("send"));
	CHECK_THAT(reject(client, "track.add", {{"type", "effect"}, {"send", 1}}), ContainsSubstring("send needs tracks"));
}

TEST_CASE("group and effect tracks for selected tracks leave out the tracks that would close a loop", "[unit]")
{
	Engine engine;
	Client client(engine);
	const Json audio = run(client, "track.add", {{"type", "audio"}});
	const ObjectId main = channel(client, channelOf(audio)).at("output").get<ObjectId>();

	// A new group in the project's Group folder plays into the folder's group channel, which can't play into it, so
	// with the folder selected, only the audio track plays into the new group (reference manual p. 546).
	const Json folder = run(client, "track.add", {{"type", "folder"}, {"name", "Group"}, {"groupChannel", true}});
	const Json both = {trackOf(folder), trackOf(audio)};
	const Json added = run(client, "track.add", {{"type", "group"}, {"projectFolder", true}, {"tracks", both}});
	CHECK(added.at("track").at("parent") == trackOf(folder));
	CHECK(channel(client, channelOf(added)).at("output") == channelOf(folder));
	CHECK(channel(client, channelOf(folder)).at("output") == main);
	CHECK(channel(client, channelOf(audio)).at("output") == channelOf(added));
	run(client, "history.undo");
	CHECK(channel(client, channelOf(audio)).at("output") == main);

	// Likewise, an effect channel that the new one plays into keeps its sends, and the audio track sends to it
	// (p. 554), also with send.
	const Json effect = run(client, "track.add", {{"type", "effect"}});
	const Json selection = {trackOf(effect), trackOf(audio)};
	for (const Json& parameters : {Json::object(), Json{{"send", 2}}})
	{
		Json add = parameters;
		add.update({{"type", "effect"}, {"output", channelOf(effect)}, {"tracks", selection}});
		const ObjectId sent = channelOf(run(client, "track.add", add));
		const size_t send = parameters.empty() ? 0 : 1;
		CHECK(channel(client, channelOf(audio)).at("sends")[send].at("destination") == sent);
		const Json kept = channel(client, channelOf(effect)).at("sends");
		CHECK(std::all_of(kept.begin(), kept.end(), [](const Json& item) { return item.at("destination") == 0; }));
		run(client, "history.undo");
	}
}

TEST_CASE(
	"group and effect tracks for selected tracks route those that can be routed and leave out the others", "[unit]")
{
	Engine engine;
	Client client(engine);
	const Json audio = run(client, "track.add", {{"type", "audio"}});
	const Json full = run(client, "track.add", {{"type", "audio"}});
	const Json midi = run(client, "track.add", {{"type", "midi"}});
	const Json marker = run(client, "track.add", {{"type", "marker"}});
	const Json folder = run(client, "track.add", {{"type", "folder"}});
	const Json inside = run(client, "track.add", {{"type", "audio"}, {"parent", trackOf(folder)}});
	const Json grouped = run(client, "track.add", {{"type", "folder"}, {"groupChannel", true}});
	const ObjectId old = channelOf(run(client, "track.add", {{"type", "effect"}}));
	Json all = Json::array();
	for (int send = 1; send <= static_cast<int>(g_maxSends); ++send)
		all.push_back({{"send", send}, {"destination", old}});
	run(client, "channel.set", sends(channelOf(full), all));
	const Json selection = {
		trackOf(audio), trackOf(full), trackOf(midi), trackOf(marker), trackOf(folder), trackOf(grouped)};
	const ObjectId main = channel(client, channelOf(inside)).at("output").get<ObjectId>();

	// The audio channels play into the group, the folder's group channel too; a folder without one stands for none of
	// the tracks inside it, which only play into the group when they are selected themselves.
	const ObjectId group = channelOf(run(client, "track.add", {{"type", "group"}, {"tracks", selection}}));
	CHECK(channel(client, channelOf(audio)).at("output") == group);
	CHECK(channel(client, channelOf(full)).at("output") == group);
	CHECK(channel(client, channelOf(grouped)).at("output") == group);
	CHECK(channel(client, channelOf(inside)).at("output") == main);

	// With send, the tracks without an audio channel are left out too.
	const ObjectId third =
		channelOf(run(client, "track.add", {{"type", "effect"}, {"tracks", selection}, {"send", 3}}));
	CHECK(channel(client, channelOf(audio)).at("sends")[2].at("destination") == third);
	CHECK(channel(client, channelOf(midi)).at("sends") == Json::array());
	run(client, "history.undo");

	// Those with a free send send to the effect channel; one without stays as it is. One undo takes it all back.
	const ObjectId effect = channelOf(run(client, "track.add", {{"type", "effect"}, {"tracks", selection}}));
	CHECK(channel(client, channelOf(audio)).at("sends")[0].at("destination") == effect);
	CHECK(channel(client, channelOf(grouped)).at("sends")[0].at("destination") == effect);
	const Json fullSends = channel(client, channelOf(full)).at("sends");
	CHECK(std::all_of(
		fullSends.begin(), fullSends.end(), [old](const Json& send) { return send.at("destination") == old; }));
	run(client, "history.undo");
	CHECK(channel(client, channelOf(audio)).at("sends")[0] == toJson(Send{}));
	CHECK(channel(client, channelOf(grouped)).at("sends")[0].at("destination") == 0);
	const Json channels = run(client, "project.get").at("channels");
	CHECK(
		std::none_of(channels.begin(), channels.end(), [effect](const Json& item) { return item.at("id") == effect; }));
}

TEST_CASE("group and effect tracks go into the project's Group and FX folders", "[unit]")
{
	Engine engine;
	Client client(engine);
	const Json group = run(client, "track.add", {{"type", "group"}, {"projectFolder", true}});
	const Json again = run(client, "track.add", {{"type", "group"}, {"projectFolder", true}});
	const Json audio = run(client, "track.add", {{"type", "audio"}});
	const Json effect = run(client, "track.add",
		{{"type", "effect"}, {"projectFolder", true}, {"tracks", Json::array({audio.at("track").at("id")})}});
	CHECK(channel(client, channelOf(audio)).at("sends")[0].at("destination") == channelOf(effect));

	const Json project = run(client, "project.get");
	std::vector<std::pair<std::string, size_t>> folders; // the top-level folders and how many tracks they have
	for (const Json& track : project.at("tracks"))
		if (track.at("type") == "folder" && track.at("parent") == 0)
			folders.emplace_back(track.at("name").get<std::string>(),
				std::count_if(project.at("tracks").begin(), project.at("tracks").end(),
					[&track](const Json& inside) { return inside.at("parent") == track.at("id"); }));
	CHECK(folders == std::vector<std::pair<std::string, size_t>>{{"Group", 2}, {"FX", 1}});
	CHECK(group.at("track").at("parent") == again.at("track").at("parent"));
	CHECK(effect.at("track").at("parent") != group.at("track").at("parent"));

	CHECK_THAT(reject(client, "track.add", {{"type", "audio"}, {"projectFolder", true}}),
		ContainsSubstring("only group, effect and VCA"));
	CHECK_THAT(reject(client, "track.add",
				   {{"type", "group"}, {"projectFolder", true}, {"parent", group.at("track").at("parent")}}),
		ContainsSubstring("other parent"));
	// One undo takes the track and the folder made for it.
	run(client, "history.undo");
	const Json undone = run(client, "project.get").at("tracks");
	CHECK(std::none_of(undone.begin(), undone.end(), [](const Json& track) { return track.at("name") == "FX"; }));
}

TEST_CASE(
	"audio send levels are discoverable automation targets and survive project files", "[integration][send-automation]")
{
	Engine engine;
	Client client(engine);
	const Json added = run(client, "track.add", {{"type", "audio"}, {"timeBase", "linear"}});
	const Json track = added.at("track").at("id");
	const Json channel = added.at("channel").at("id");
	const Json target = {{"type", "sendLevel"}, {"number", 16}};
	run(client, "project.set", {{"maxVolume", 12.0}});
	const Json parameters = run(client, "parameter.list", {{"channel", channel}}).at("parameters");
	CHECK(std::count_if(parameters.begin(), parameters.end(),
			  [](const Json& item) { return item.at("target").at("type") == "sendLevel"; }) == 16);
	run(client, "parameter.set", {{"channel", channel}, {"target", target}, {"text", "-12 dB"}});
	CHECK(
		run(client, "parameter.get", {{"channel", channel}, {"target", target}}).at("parameter").at("value") == -12.0);
	const Json lane = run(client, "automationLane.add", {{"track", track}, {"target", target}}).at("lane").at("id");
	run(client, "automationPoint.add", {{"lane", lane}, {"points", {{{"position", 0}, {"value", -6.0}}}}});
	run(client, "automationPoint.add", {{"lane", lane}, {"points", {{{"position", 1000}, {"value", 12.0}}}}});
	run(client, "project.set", {{"maxVolume", 6.0}});
	const Json lowered = run(client, "automationLane.list", {{"track", track}}).at("lanes").at(0).at("points");
	CHECK(lowered.at(1).at("value") == 6.0);
	const Json targets = run(client, "automationLane.targets", {{"track", track}}).at("targets");
	const auto found = std::find_if(
		targets.begin(), targets.end(), [&target](const Json& item) { return item.at("target") == target; });
	REQUIRE(found != targets.end());
	CHECK(found->at("group") == "Sends");
	CHECK(found->at("lane") == lane);
	const gnubase::test::TempDir dir;
	const std::string path = (dir.path() / "send-automation.dawproject").u8string();
	const Json before = run(client, "project.get");
	run(client, "project.save", {{"path", path}});
	run(client, "project.new");
	run(client, "project.load", {{"path", path}});
	CHECK(run(client, "project.get") == before);
	Json invalidFile = before;
	invalidFile.at("automation").at(0).at("target")["number"] = 17;
	CHECK(projectFromJson(invalidFile).automation.empty()); // left out with a warning (#2954)
	for (const int number : {0, 17})
	{
		const Json invalid = {{"type", "sendLevel"}, {"number", number}};
		CHECK(!client.call("automationLane.add", {{"track", track}, {"target", invalid}}).ok());
		CHECK(!client.call("parameter.get", {{"channel", channel}, {"target", invalid}}).ok());
	}
	const Json midi = run(client, "track.add", {{"type", "midi"}});
	CHECK(!client.call("automationLane.add", {{"track", midi.at("track").at("id")}, {"target", target}}).ok());
}

TEST_CASE("channel.set sets direct routing slots, switches and sums them and undoes", "[unit]")
{
	Engine engine;
	Client client(engine);
	const ObjectId audio = channelOf(run(client, "track.add", {{"type", "audio"}}));
	const ObjectId effect = channelOf(run(client, "track.add", {{"type", "effect"}}));
	const ObjectId group = channelOf(run(client, "track.add", {{"type", "group"}}));
	const ObjectId midi = channelOf(run(client, "track.add", {{"type", "midi"}}));
	const Json project = run(client, "project.get");
	const ObjectId main = std::find_if(project.at("busses").begin(), project.at("busses").end(),
		[](const Json& bus) { return bus.at("mainMix") == true; })
							  ->at("id")
							  .get<ObjectId>();
	const ObjectId inputBus = std::find_if(project.at("busses").begin(), project.at("busses").end(),
		[](const Json& bus) { return bus.at("direction") == "input"; })
								  ->at("id")
								  .get<ObjectId>();

	// Eight slots: the first mirrors the main output and is active, the others are empty and off.
	const Json fresh = channel(client, audio).at("directRouting");
	CHECK(fresh.at("summing") == false);
	REQUIRE(fresh.at("routes").size() == 8);
	CHECK(fresh.at("routes")[0] == Json({{"destination", main}, {"active", true}}));
	CHECK(fresh.at("routes")[1] == Json({{"destination", 0}, {"active", false}}));
	CHECK(channel(client, midi).at("directRouting") == Json({{"summing", false}, {"routes", Json::array()}}));

	// Activating another slot switches to it; only what the item names changes.
	run(client, "channel.set",
		{{"channel", audio},
			{"directRouting", {{"routes", {{{"slot", 2}, {"destination", effect}, {"active", true}}}}}}});
	Json routes = channel(client, audio).at("directRouting").at("routes");
	CHECK(routes[0].at("active") == false);
	CHECK(routes[1] == Json({{"destination", effect}, {"active", true}}));
	CHECK(channel(client, audio).at("output") == main);
	run(client, "channel.set",
		{{"channel", audio},
			{"directRouting", {{"routes", {{{"slot", 3}, {"destination", group}, {"active", true}}}}}}});
	routes = channel(client, audio).at("directRouting").at("routes");
	CHECK(routes[1].at("active") == false);
	CHECK(routes[2] == Json({{"destination", group}, {"active", true}}));

	// Summing lets several slots play together; turning it off leaves the lowest active one.
	run(client, "channel.set",
		{{"channel", audio}, {"directRouting", {{"summing", true}, {"routes", {{{"slot", 2}, {"active", true}}}}}}});
	routes = channel(client, audio).at("directRouting").at("routes");
	CHECK(channel(client, audio).at("directRouting").at("summing") == true);
	CHECK(routes[1].at("active") == true);
	CHECK(routes[2].at("active") == true);
	run(client, "channel.set", {{"channel", audio}, {"directRouting", {{"summing", false}}}});
	routes = channel(client, audio).at("directRouting").at("routes");
	CHECK(routes[0].at("active") == false);
	CHECK(routes[1].at("active") == true);
	CHECK(routes[2].at("active") == false);

	// The first slot's destination is the channel's output; another slot can't keep it as well.
	run(client, "channel.set",
		{{"channel", audio}, {"directRouting", {{"routes", {{{"slot", 3}, {"destination", 0}}}}}}});
	run(client, "channel.set",
		{{"channel", audio},
			{"directRouting", {{"routes", {{{"slot", 1}, {"destination", group}, {"active", true}}}}}}});
	CHECK(channel(client, audio).at("output") == group);
	CHECK(channel(client, audio).at("directRouting").at("routes")[0].at("destination") == group);
	CHECK(channel(client, audio).at("directRouting").at("routes")[0].at("active") == true);
	run(client, "history.undo");
	CHECK(channel(client, audio).at("output") == main);

	// Clearing the active destination deactivates it and falls back to the main output.
	run(client, "channel.set",
		{{"channel", audio},
			{"directRouting", {{"routes", {{{"slot", 2}, {"destination", effect}, {"active", true}}}}}}});
	run(client, "channel.set",
		{{"channel", audio}, {"directRouting", {{"routes", {{{"slot", 2}, {"destination", 0}}}}}}});
	routes = channel(client, audio).at("directRouting").at("routes");
	CHECK(routes[0].at("active") == true);
	CHECK(routes[1] == Json({{"destination", 0}, {"active", false}}));

	// Refusals: slot, empty active slot, destination type, MIDI channels and loops.
	CHECK_THAT(reject(client, "channel.set", {{"channel", audio}, {"directRouting", {{"routes", {{{"slot", 0}}}}}}}),
		ContainsSubstring("direct routing slot"));
	CHECK_THAT(reject(client, "channel.set", {{"channel", audio}, {"directRouting", {{"routes", {{{"slot", 9}}}}}}}),
		ContainsSubstring("direct routing slot"));
	CHECK_THAT(reject(client, "channel.set",
				   {{"channel", audio}, {"directRouting", {{"routes", {{{"slot", 4}, {"active", true}}}}}}}),
		ContainsSubstring("destination"));
	CHECK_THAT(reject(client, "channel.set",
				   {{"channel", audio}, {"directRouting", {{"routes", {{{"slot", 2}, {"destination", inputBus}}}}}}}),
		ContainsSubstring("direct routing"));
	CHECK_THAT(reject(client, "channel.set",
				   {{"channel", audio}, {"directRouting", {{"routes", {{{"slot", 2}, {"destination", audio}}}}}}}),
		ContainsSubstring("direct routing"));
	CHECK_THAT(reject(client, "channel.set", {{"channel", midi}, {"directRouting", {{"summing", true}}}}),
		ContainsSubstring("direct routing"));
	run(client, "channel.set", {{"channel", group}, {"output", effect}});
	CHECK_THAT(reject(client, "channel.set",
				   {{"channel", effect}, {"directRouting", {{"routes", {{{"slot", 2}, {"destination", group}}}}}}}),
		ContainsSubstring("loop"));
	CHECK_THAT(reject(client, "channel.set",
				   {{"channel", effect}, {"directRouting", {{"routes", {{{"slot", 2}, {"destination", effect}}}}}}}),
		ContainsSubstring("loop"));

	// Undo takes the last change back.
	run(client, "channel.set", {{"channel", audio}, {"directRouting", {{"summing", true}}}});
	run(client, "history.undo");
	CHECK(channel(client, audio).at("directRouting").at("summing") == false);
}

TEST_CASE("direct routing refuses a destination another slot already uses", "[unit]")
{
	Engine engine;
	Client client(engine);
	const ObjectId audio = channelOf(run(client, "track.add", {{"type", "audio"}}));
	const ObjectId effect = channelOf(run(client, "track.add", {{"type", "effect"}}));
	const ObjectId group = channelOf(run(client, "track.add", {{"type", "group"}}));
	const Json project = run(client, "project.get");
	const ObjectId main = std::find_if(project.at("busses").begin(), project.at("busses").end(),
		[](const Json& bus) { return bus.at("mainMix") == true; })
							  ->at("id")
							  .get<ObjectId>();
	run(client, "channel.set",
		{{"channel", audio},
			{"directRouting", {{"routes", {{{"slot", 2}, {"destination", effect}, {"active", true}}}}}}});

	// Another slot can't take the destination slot 2 uses.
	const std::string repeated = reject(client, "channel.set",
		{{"channel", audio}, {"directRouting", {{"routes", {{{"slot", 3}, {"destination", effect}}}}}}});
	CHECK_THAT(repeated, ContainsSubstring("direct routing slot 3"));
	CHECK_THAT(repeated, ContainsSubstring("already uses"));
	CHECK(channel(client, audio).at("directRouting").at("routes")[2] == Json({{"destination", 0}, {"active", false}}));

	// Neither can one command give two slots the same destination.
	CHECK_THAT(
		reject(client, "channel.set",
			{{"channel", audio},
				{"directRouting",
					{{"routes", {{{"slot", 3}, {"destination", group}}, {{"slot", 4}, {"destination", group}}}}}}}),
		ContainsSubstring("already uses"));
	CHECK(channel(client, audio).at("directRouting").at("routes")[2] == Json({{"destination", 0}, {"active", false}}));

	// Slot 1 mirrors the output, so neither another slot's output nor its destination may repeat it.
	CHECK_THAT(reject(client, "channel.set",
				   {{"channel", audio}, {"directRouting", {{"routes", {{{"slot", 3}, {"destination", main}}}}}}}),
		ContainsSubstring("already uses"));
	CHECK_THAT(reject(client, "channel.set",
				   {{"channel", audio}, {"directRouting", {{"routes", {{{"slot", 1}, {"destination", effect}}}}}}}),
		ContainsSubstring("already uses"));
	CHECK_THAT(
		reject(client, "channel.set", {{"channel", audio}, {"output", effect}}), ContainsSubstring("already uses"));
	CHECK(channel(client, audio).at("output") == main);

	// A change that leaves every slot with its own destination is accepted.
	run(client, "channel.set",
		{{"channel", audio}, {"output", effect},
			{"directRouting", {{"routes", {{{"slot", 2}, {"destination", group}}}}}}});
	CHECK(channel(client, audio).at("output") == effect);
	CHECK(channel(client, audio).at("directRouting").at("routes")[1].at("destination") == group);
}

TEST_CASE("direct routing goes on to the selected channels and to the channels of a routing link group", "[unit]")
{
	Engine engine;
	Client client(engine);
	const ObjectId a = channelOf(run(client, "track.add", {{"type", "audio"}}));
	const ObjectId b = channelOf(run(client, "track.add", {{"type", "audio"}}));
	const ObjectId c = channelOf(run(client, "track.add", {{"type", "audio"}}));
	const ObjectId midi = channelOf(run(client, "track.add", {{"type", "midi"}}));
	const ObjectId effect = channelOf(run(client, "track.add", {{"type", "effect"}}));
	const ObjectId group = channelOf(run(client, "track.add", {{"type", "group"}}));
	const ObjectId other = channelOf(run(client, "track.add", {{"type", "group"}}));
	const auto routes = [&client](ObjectId id) { return channel(client, id).at("directRouting"); };
	const auto set = [&client](ObjectId id, const Json& direct, Json more = Json::object())
	{
		more["channel"] = id;
		more["directRouting"] = direct;
		return client.call("channel.set", std::move(more));
	};

	// Several selected channels (Shift+Alt, p. 492): destination and activation go on to the channels in quickLink, in
	// one undo step; a MIDI channel and a channel whose other slot already uses the destination keep their own.
	run(client, "channel.set",
		{{"channel", c}, {"directRouting", {{"routes", {{{"slot", 3}, {"destination", effect}}}}}}});
	const Json slot2 = {{"routes", {{{"slot", 2}, {"destination", effect}, {"active", true}}}}};
	REQUIRE(set(a, slot2, {{"quickLink", {b, c, midi}}}).ok());
	CHECK(routes(a).at("routes")[1] == Json({{"destination", effect}, {"active", true}}));
	CHECK(routes(b).at("routes")[1] == Json({{"destination", effect}, {"active", true}}));
	CHECK(routes(b).at("routes")[0].at("active") == false);
	CHECK(routes(c).at("routes")[1] == Json({{"destination", 0}, {"active", false}}));
	CHECK(routes(c).at("routes")[0].at("active") == true);
	run(client, "history.undo");
	CHECK(routes(a).at("routes")[1] == Json({{"destination", 0}, {"active", false}}));
	CHECK(routes(b).at("routes")[1] == Json({{"destination", 0}, {"active", false}}));
	CHECK(routes(c).at("routes")[2].at("destination") == effect);

	// A slot the other channel can't switch to (no destination) leaves it as it is; Summing Mode goes on as given.
	REQUIRE(set(a, {{"routes", {{{"slot", 2}, {"destination", group}, {"active", true}}}}}, {{"quickLink", {b}}}).ok());
	REQUIRE(set(a, {{"summing", true}, {"routes", {{{"slot", 1}, {"active", true}}}}}, {{"quickLink", {b, c}}}).ok());
	for (const ObjectId id : {a, b, c})
		CHECK(routes(id).at("summing") == true);
	CHECK(routes(b).at("routes")[0].at("active") == true);
	CHECK(routes(b).at("routes")[1].at("active") == true);
	CHECK(routes(c).at("routes")[1].at("active") == false);
	run(client, "history.undo");
	run(client, "history.undo");

	// Activating a slot alone (as the Shift+Alt slot button sends it) leaves a channel with no destination in that
	// slot as it is, and a destination that would make a loop for a channel in quickLink, such as the destination
	// group itself, stays out of that channel.
	REQUIRE(set(a, {{"routes", {{{"slot", 2}, {"destination", effect}}}}}, {{"quickLink", {b}}}).ok());
	REQUIRE(set(a, {{"routes", {{{"slot", 2}, {"active", true}}}}}, {{"quickLink", {b, c}}}).ok());
	CHECK(routes(a).at("routes")[1] == Json({{"destination", effect}, {"active", true}}));
	CHECK(routes(b).at("routes")[1] == Json({{"destination", effect}, {"active", true}}));
	CHECK(routes(c).at("routes")[1] == Json({{"destination", 0}, {"active", false}}));
	REQUIRE(set(a, {{"routes", {{{"slot", 3}, {"destination", other}}}}}, {{"quickLink", {b, other}}}).ok());
	CHECK(routes(a).at("routes")[2].at("destination") == other);
	CHECK(routes(b).at("routes")[2].at("destination") == other);
	CHECK(routes(other).at("routes")[2].at("destination") == 0);
	for (int i = 0; i < 3; ++i)
		run(client, "history.undo");
	CHECK(routes(a).at("routes")[1] == Json({{"destination", 0}, {"active", false}}));

	// A link group that links the routing passes the direct routing on (p. 458), unless linked is false.
	const ObjectId linkGroup =
		run(client, "linkGroup.add", {{"channels", {a, b}}}).at("group").at("id").get<ObjectId>();
	REQUIRE(set(a, {{"summing", true}, {"routes", {{{"slot", 2}, {"destination", effect}, {"active", true}}}}}).ok());
	CHECK(routes(b).at("summing") == true);
	CHECK(routes(b).at("routes")[1] == Json({{"destination", effect}, {"active", true}}));
	CHECK(routes(c).at("summing") == false);
	REQUIRE(set(a, {{"routes", {{{"slot", 3}, {"destination", group}}}}}, {{"linked", false}}).ok());
	CHECK(routes(b).at("routes")[2].at("destination") == 0);
	run(client, "linkGroup.set", {{"group", linkGroup}, {"routing", false}});
	REQUIRE(set(a, {{"routes", {{{"slot", 4}, {"destination", other}}}}}).ok());
	CHECK(routes(b).at("routes")[3].at("destination") == 0);
}

TEST_CASE("project.load drops direct routing slots that repeat an earlier slot's destination", "[integration]")
{
	const gnubase::test::TempDir dir;
	const std::string path = (dir.path() / "direct-routing-repeat.dawproject").u8string();
	Engine engine;
	Client client(engine);
	const ObjectId audio = channelOf(run(client, "track.add", {{"type", "audio"}}));
	const ObjectId effect = channelOf(run(client, "track.add", {{"type", "effect"}}));
	const ObjectId group = channelOf(run(client, "track.add", {{"type", "group"}}));
	const Json project = run(client, "project.get");
	const ObjectId main = std::find_if(project.at("busses").begin(), project.at("busses").end(),
		[](const Json& bus) { return bus.at("mainMix") == true; })
							  ->at("id")
							  .get<ObjectId>();
	Json initial = Json::array();
	initial.push_back({{"slot", 2}, {"destination", effect}, {"active", true}});
	initial.push_back({{"slot", 3}, {"destination", group}, {"active", true}});
	run(client, "channel.set",
		{{"channel", audio}, {"directRouting", {{"summing", true}, {"routes", std::move(initial)}}}});
	run(client, "project.save", {{"path", path}});
	auto entries = gnubase::test::readZip(path);
	Json extension = Json::parse(entries.at("gnubase.json"));
	for (Json& item : extension.at("project").at("channels"))
		if (item.at("id") == audio)
		{
			Json& routes = item.at("directRouting").at("routes");
			routes[2]["destination"] = effect;                           // slot 3 repeats slot 2
			routes[3] = Json({{"destination", main}, {"active", true}}); // slot 4 repeats slot 1's output
		}
	entries["gnubase.json"] = extension.dump();
	gnubase::test::writeZip(path, entries);

	run(client, "project.new");
	const Json loaded = run(client, "project.load", {{"path", path}});
	const Json& warnings = loaded.at("warnings");
	REQUIRE(warnings.size() == 2);
	for (const Json& warning : warnings)
	{
		CHECK_THAT(warning.get<std::string>(), ContainsSubstring("direct routing"));
		CHECK_THAT(warning.get<std::string>(), ContainsSubstring("already uses"));
	}
	CHECK_THAT(warnings.at(0).get<std::string>(), ContainsSubstring("slot 3"));
	CHECK_THAT(warnings.at(1).get<std::string>(), ContainsSubstring("slot 4"));
	const Json repaired = channel(client, audio).at("directRouting").at("routes");
	CHECK(repaired[0] == Json({{"destination", main}, {"active", true}}));
	CHECK(repaired[1] == Json({{"destination", effect}, {"active", true}}));
	CHECK(repaired[2] == Json({{"destination", 0}, {"active", false}}));
	CHECK(repaired[3] == Json({{"destination", 0}, {"active", false}}));
	CHECK(channel(client, audio).at("output") == main);
	CHECK(channel(client, audio).at("directRouting").at("summing") == true);

	// Saving the repaired project keeps it, and opening it again needs no repair.
	run(client, "project.save", {{"path", path}});
	run(client, "project.new");
	CHECK(run(client, "project.load", {{"path", path}}).at("warnings").empty());
	CHECK(channel(client, audio).at("directRouting").at("routes") == repaired);
}

TEST_CASE("direct routing connects a channel after its fader to its active destinations", "[integration]")
{
	const double half = gain(-6.0);
	{
		Sends mixer;
		run(mixer.client, "channel.set", {{"channel", mixer.effect}, {"volume", -6.0}});
		run(mixer.client, "audio.render", {{"frames", 1000}});
		checkGain(mixer.output(1000), 1.0);
	}
	// Only the direct route plays: the track's audio goes through the effect channel.
	{
		Sends mixer;
		run(mixer.client, "channel.set", {{"channel", mixer.effect}, {"volume", -6.0}});
		mixer.set({{"directRouting", {{"routes", {{{"slot", 2}, {"destination", mixer.effect}, {"active", true}}}}}}});
		run(mixer.client, "audio.render", {{"frames", 1000}});
		checkGain(mixer.output(1000), half);
	}
	// Summing plays through the main output and the effect channel.
	{
		Sends mixer;
		run(mixer.client, "channel.set", {{"channel", mixer.effect}, {"volume", -6.0}});
		mixer.set({{"directRouting",
			{{"summing", true}, {"routes", {{{"slot", 2}, {"destination", mixer.effect}, {"active", true}}}}}}});
		run(mixer.client, "audio.render", {{"frames", 1000}});
		checkGain(mixer.output(1000), 1.0 + half);
	}
	// Both destinations are after the fader.
	{
		Sends mixer;
		run(mixer.client, "channel.set", {{"channel", mixer.effect}, {"volume", -6.0}});
		mixer.set({{"volume", -6.0},
			{"directRouting",
				{{"summing", true}, {"routes", {{{"slot", 2}, {"destination", mixer.effect}, {"active", true}}}}}}});
		run(mixer.client, "audio.render", {{"frames", 1000}});
		checkGain(mixer.output(1000), half * (1.0 + half));
	}
}

TEST_CASE("a direct route carries the channel's post-fader slots", "[integration]")
{
	const auto render = [](bool route)
	{
		Sends mixer;
		const Json slot = run(mixer.client, "plugin.insert", {{"channel", mixer.track}, {"plugin", "builtin:gainPan"}})
							  .at("slot")
							  .at("id");
		gnubase::test::waitForPlugin(mixer.client, slot);
		run(mixer.client, "parameter.set",
			{{"channel", mixer.track}, {"target", {{"type", "plugin"}, {"slot", slot}, {"parameter", 0}}},
				{"value", -12.0}});
		mixer.set({{"preFaderSlots", 0}});
		if (route)
			mixer.set(
				{{"directRouting", {{"routes", {{{"slot", 2}, {"destination", mixer.effect}, {"active", true}}}}}}});
		run(mixer.client, "audio.render", {{"frames", 1000}});
		return mixer.output(1000);
	};
	const std::vector<float> main = render(false);
	checkGain(main, gain(-12.0)); // the post-fader slot changes the signal
	const std::vector<float> routed = render(true);
	REQUIRE(routed.size() == main.size());
	size_t wrong = 0;
	size_t first = 0;
	for (size_t i = 0; i < main.size(); ++i)
		if (std::abs(routed[i] - main[i]) > 1e-6 && wrong++ == 0)
			first = i;
	INFO(wrong << " wrong frames, the first at " << first << ": " << routed[first] << " instead of " << main[first]);
	CHECK(!wrong);
}

TEST_CASE("direct routing adds graph edges only for its active destinations", "[unit]")
{
	Engine engine;
	Client client(engine);
	const ObjectId audio = channelOf(run(client, "track.add", {{"type", "audio"}}));
	const ObjectId effect = channelOf(run(client, "track.add", {{"type", "effect"}}));
	const Json fresh = run(client, "graph.get");
	REQUIRE(fresh.at("nodes").size() == 4);
	CHECK(fresh.at("nodes")[1].at("audioInputs") == Json::array({2, 3}));
	CHECK(fresh.at("nodes")[3].at("audioInputs") == Json::array());

	run(client, "channel.set",
		{{"channel", audio},
			{"directRouting", {{"routes", {{{"slot", 2}, {"destination", effect}, {"active", true}}}}}}});
	const Json routed = run(client, "graph.get");
	CHECK(routed.at("nodes")[1].at("audioInputs") == Json::array({3}));
	CHECK(routed.at("nodes")[3].at("audioInputs") == Json::array({2}));

	run(client, "channel.set",
		{{"channel", audio}, {"directRouting", {{"summing", true}, {"routes", {{{"slot", 1}, {"active", true}}}}}}});
	const Json summed = run(client, "graph.get");
	CHECK(summed.at("nodes")[1].at("audioInputs") == Json::array({2, 3}));
	CHECK(summed.at("nodes")[3].at("audioInputs") == Json::array({2}));
	CHECK(summed.at("order").size() == summed.at("nodes").size());

	// A configured but inactive destination adds no edge.
	run(client, "channel.set",
		{{"channel", audio}, {"directRouting", {{"routes", {{{"slot", 2}, {"active", false}}}}}}});
	const Json main = run(client, "graph.get");
	CHECK(main.at("nodes")[1].at("audioInputs") == Json::array({2, 3}));
	CHECK(main.at("nodes")[3].at("audioInputs") == Json::array());
}

TEST_CASE("direct routing is remapped, cleared and saved with its channel", "[unit]")
{
	Engine engine;
	Client client(engine);
	const Json folder = run(client, "track.add", {{"type", "folder"}});
	const ObjectId folderTrack = trackOf(folder);
	const Json audioAdded = run(client, "track.add", {{"type", "audio"}, {"parent", folderTrack}});
	const ObjectId audio = channelOf(audioAdded);
	const Json groupAdded = run(client, "track.add", {{"type", "group"}, {"parent", folderTrack}});
	const ObjectId group = channelOf(groupAdded);
	run(client, "channel.set",
		{{"channel", audio},
			{"directRouting", {{"routes", {{{"slot", 2}, {"destination", group}, {"active", true}}}}}}});

	// Duplicating a folder sends the copies of the channels inside it to the copies of their destinations.
	const Json copied = run(client, "track.duplicate", {{"track", folderTrack}});
	const ObjectId copyFolder = trackOf(copied);
	ObjectId copyAudio = 0;
	ObjectId copyGroup = 0;
	const Json project = run(client, "project.get");
	for (const Json& track : project.at("tracks"))
		if (track.at("parent") == copyFolder)
		{
			if (track.at("type") == "audio")
				copyAudio = track.at("channel").get<ObjectId>();
			else if (track.at("type") == "group")
				copyGroup = track.at("channel").get<ObjectId>();
		}
	REQUIRE(copyAudio != 0);
	REQUIRE(copyGroup != 0);
	CHECK(channel(client, copyAudio).at("directRouting").at("routes")[1].at("destination") == copyGroup);
	CHECK(channel(client, copyAudio).at("directRouting").at("routes")[1].at("active") == true);
	CHECK(channel(client, audio).at("directRouting").at("routes")[1].at("destination") == group);

	// Removing the destination clears the route and falls back to the main output.
	run(client, "track.remove", {{"track", trackOf(groupAdded)}});
	Json routes = channel(client, audio).at("directRouting").at("routes");
	CHECK(routes[1] == Json({{"destination", 0}, {"active", false}}));
	CHECK(routes[0].at("active") == true);

	// The project file keeps the routes.
	run(client, "channel.set",
		{{"channel", audio},
			{"directRouting", {{"routes", {{{"slot", 2}, {"destination", copyGroup}, {"active", true}}}}}}});
	const gnubase::test::TempDir dir;
	const std::string path = (dir.path() / "direct-routing.dawproject").u8string();
	const Json before = run(client, "project.get");
	run(client, "project.save", {{"path", path}});
	run(client, "project.new");
	run(client, "project.load", {{"path", path}});
	CHECK(run(client, "project.get") == before);

	// A hand-edited file drops an invalid or looping route and falls back to the main output.
	Json edited = before;
	for (Json& item : edited.at("channels"))
		if (item.at("id") == audio)
			item.at("directRouting")["routes"][1]["destination"] = audio;
	const Project loaded = projectFromJson(edited);
	const DirectRouting& route = loaded.channels.at(audio).directRouting;
	CHECK(route.destinations[0] == 0);
	CHECK(route.actives == 1);
}

TEST_CASE("old native post fader sends retain their link to the channel pan", "[unit][send-panners]")
{
	Sends mixer;
	mixer.set({{"sends",
		{{{"send", 1}, {"destination", mixer.effect}},
			{{"send", 2}, {"destination", mixer.effect}, {"preFader", true}}}}});
	Json saved = run(mixer.client, "project.get");
	CHECK(!projectFromJson(saved).channels.at(mixer.track).sends[0].linkPan);
	for (Json& item : saved.at("channels"))
		for (Json& send : item.at("sends"))
			for (const char* field : {"pan", "panLeft", "panRight", "panner", "linkPan"})
				send.erase(field);
	const Project legacy = projectFromJson(saved);
	CHECK(legacy.channels.at(mixer.track).sends[0].linkPan);
	CHECK(!legacy.channels.at(mixer.track).sends[1].linkPan);
}

namespace
{
	// The track's sixteen sends, each to an effect channel of its own at a level of its own, and the stereo output
	// after it has played for a while on the given number of threads.
	std::vector<float> renderSixteenSends(bool pre, int threads)
	{
		Sends mixer(64);
		mixer.set({{"volume", -6.0}});
		Json items = Json::array();
		for (int number = 1; number <= 16; ++number)
		{
			const ObjectId destination =
				number == 1 ? mixer.effect : channelOf(run(mixer.client, "track.add", {{"type", "effect"}}));
			items.push_back({{"send", number}, {"destination", destination}, {"on", true}, {"level", -12.0 - number},
				{"preFader", pre}});
		}
		run(mixer.client, "channel.set", sends(mixer.track, items));
		run(mixer.client, "audio.setProcessing", {{"multiProcessing", threads > 1}, {"threads", threads}});
		run(mixer.client, "audio.render", {{"frames", 1000}});
		return mixer.output(1000);
	}
}

TEST_CASE(
	"all sixteen sends are heard at their levels, before or after the fader, and the same on any number of threads",
	"[integration][send-automation]")
{
	const bool pre = GENERATE(false, true);
	const std::vector<float> output = renderSixteenSends(pre, 1);
	double total = gain(-6.0);
	for (int number = 1; number <= 16; ++number)
		total += (pre ? 1.0 : gain(-6.0)) * gain(-12.0 - number);
	checkGain(output, total);
	for (const int threads : {2, 4})
		CHECK(renderSixteenSends(pre, threads) == output);
}

namespace
{
	Json directRoute(int number)
	{
		return {{"type", "directRoute"}, {"number", number}};
	}

	// Slot 2 of the track's direct routing: the effect channel.
	Json slot2(Json changes)
	{
		changes["slot"] = 2;
		return {{"routes", Json::array({std::move(changes)})}};
	}

	Json routesOf(Client& client, ObjectId id)
	{
		return channel(client, id).at("directRouting").at("routes");
	}

	// The values of the track's lane of a direct routing slot, in time order.
	std::vector<double> switches(Client& client, ObjectId trackId, int number)
	{
		const Json lanes = run(client, "automationLane.list", {{"track", trackId}}).at("lanes");
		std::vector<std::pair<double, double>> points;
		for (const Json& lane : lanes)
			if (lane.at("target") == directRoute(number))
				for (const Json& point : lane.at("points"))
					points.emplace_back(point.at("position").get<double>(), point.at("value").get<double>());
		std::sort(points.begin(), points.end());
		std::vector<double> values;
		values.reserve(points.size());
		for (const auto& [position, value] : points)
			values.push_back(value);
		return values;
	}

	// The value of the point at position in the track's lane of a direct routing slot, or -1 without one.
	double switchAt(Client& client, ObjectId trackId, int number, double position)
	{
		const Json lanes = run(client, "automationLane.list", {{"track", trackId}}).at("lanes");
		for (const Json& lane : lanes)
			if (lane.at("target") == directRoute(number))
				for (const Json& point : lane.at("points"))
					if (point.at("position").get<double>() == position)
						return point.at("value").get<double>();
		return -1.0;
	}
}

TEST_CASE("direct routing switches are stepped automation targets", "[integration][direct-route-automation]")
{
	Sends mixer;
	const Json targets = run(mixer.client, "automationLane.targets", {{"track", mixer.trackId}}).at("targets");
	const auto found = std::find_if(
		targets.begin(), targets.end(), [](const Json& item) { return item.at("target") == directRoute(2); });
	REQUIRE(found != targets.end());
	CHECK(found->at("group") == "Direct Routing");
	CHECK(found->at("stepped") == true);
	for (const int number : {0, 9})
		CHECK(
			!mixer.client.call("automationLane.add", {{"track", mixer.trackId}, {"target", directRoute(number)}}).ok());

	// As channel.set: a slot needs a destination, and without Summing Mode activating one switches to it.
	CHECK_THAT(
		reject(mixer.client, "parameter.set", {{"channel", mixer.track}, {"target", directRoute(2)}, {"value", 1.0}}),
		ContainsSubstring("destination"));
	mixer.set({{"directRouting", slot2({{"destination", mixer.effect}})}});
	run(mixer.client, "parameter.set", {{"channel", mixer.track}, {"target", directRoute(2)}, {"value", 1.0}});
	CHECK(routesOf(mixer.client, mixer.track)[0].at("active") == false);
	CHECK(routesOf(mixer.client, mixer.track)[1].at("active") == true);

	run(mixer.client, "automationLane.add", {{"track", mixer.trackId}, {"target", directRoute(2)}});
	const Json before = run(mixer.client, "project.get");
	const gnubase::test::TempDir dir;
	const std::string path = (dir.path() / "direct-routes.dawproject").u8string();
	run(mixer.client, "project.save", {{"path", path}});
	run(mixer.client, "project.load", {{"path", path}});
	CHECK(run(mixer.client, "project.get") == before);
}

TEST_CASE("direct routing switch automation switches destinations from its points on",
	"[integration][direct-route-automation]")
{
	const int blockSize = GENERATE(64, 127);
	const bool reading = GENERATE(false, true);
	Sends mixer(blockSize);
	run(mixer.client, "channel.set", {{"channel", mixer.effect}, {"volume", -6.0}});
	mixer.set({{"directRouting", slot2({{"destination", mixer.effect}})}});
	run(mixer.client, "track.set", {{"track", mixer.trackId}, {"timeBase", "linear"}});
	for (const int number : {1, 2})
	{
		const Json lane = run(mixer.client, "automationLane.add",
			{{"track", mixer.trackId}, {"target", directRoute(number)}, {"read", reading}})
							  .at("lane")
							  .at("id");
		const double first = number == 1 ? 1.0 : 0.0;
		run(mixer.client, "automationPoint.add",
			{{"lane", lane},
				{"points",
					{{{"position", 0}, {"value", first}}, {{"position", 300}, {"value", 1.0 - first}},
						{{"position", 700}, {"value", first}}}}});
	}
	// A reading switch puts every configured destination behind a gate; without one, only the active ones connect.
	const Json nodes = run(mixer.client, "graph.get").at("nodes");
	CHECK(std::count_if(nodes.begin(), nodes.end(),
			  [](const Json& node) { return node.at("kind") == "directRoute"; }) == (reading ? 2 : 0));
	run(mixer.client, "transport.play");
	run(mixer.client, "audio.render", {{"frames", 1100}});
	// The main output until 300, the effect channel (at -6 dB) until 700, then the main output again; each switch
	// declicks over 5 ms.
	checkGain(mixer.output(1000),
		[reading](size_t frame)
		{
			double effect = 0.0;
			if (reading && frame >= 300 && frame < 700)
				effect = std::min(1.0, static_cast<double>(frame - 300) / 240.0);
			if (reading && frame >= 700)
				effect = std::max(0.0, 1.0 - (static_cast<double>(frame - 700) / 240.0));
			return (1.0 - effect) + (effect * gain(-6.0));
		});
}

TEST_CASE("direct routing switches are recorded in write passes, for every channel they go to",
	"[integration][direct-route-automation]")
{
	const std::string mode = GENERATE("touch", "latch");
	const bool parameter = GENERATE(false, true);
	const bool group = GENERATE(false, true); // the other channel: in a link group that links the routing, or Q-Linked
	Sends mixer;
	const Json added = run(mixer.client, "track.add", {{"type", "audio"}});
	const ObjectId other = channelOf(added);
	const ObjectId otherTrack = trackOf(added);
	for (const ObjectId id : {mixer.track, other})
		run(mixer.client, "channel.set", {{"channel", id}, {"directRouting", slot2({{"destination", mixer.effect}})}});
	for (const ObjectId id : {mixer.trackId, otherTrack})
		run(mixer.client, "track.set", {{"track", id}, {"writeAutomation", true}});
	if (group)
		run(mixer.client, "linkGroup.add", {{"channels", {mixer.track, other}}});
	run(mixer.client, "automation.set", {{"writeMode", mode}});
	run(mixer.client, "transport.play");
	run(mixer.client, "audio.render", {{"frames", 64}});
	Json command = {{"channel", mixer.track}};
	if (!group)
		command["quickLink"] = {other};
	if (parameter)
	{
		command["target"] = directRoute(2);
		command["value"] = 1.0;
	}
	else
	{
		command["directRouting"] = slot2({{"active", true}});
	}
	run(mixer.client, parameter ? "parameter.set" : "channel.set", command);
	// Releasing the button keeps the switch, in touch mode too: switches latch.
	run(mixer.client, "channel.set", {{"channel", mixer.track}, {"released", true}});
	CHECK(!run(mixer.client, "automation.get").at("writingLanes").empty());
	run(mixer.client, "transport.stop");
	for (const ObjectId id : {mixer.trackId, otherTrack})
	{
		// The state before the switch from the project's start, then the switch.
		CHECK(switches(mixer.client, id, 1) == std::vector<double>{1.0, 0.0});
		CHECK(switches(mixer.client, id, 2) == std::vector<double>{0.0, 1.0});
	}
}

TEST_CASE("a recorded direct routing switch plays back where it was made", "[integration][direct-route-automation]")
{
	Sends mixer;
	run(mixer.client, "channel.set", {{"channel", mixer.effect}, {"volume", -6.0}});
	mixer.set({{"directRouting", slot2({{"destination", mixer.effect}})}});
	run(mixer.client, "track.set", {{"track", mixer.trackId}, {"timeBase", "linear"}, {"writeAutomation", true}});
	run(mixer.client, "transport.play");
	run(mixer.client, "audio.render", {{"frames", 64}});
	mixer.set({{"directRouting", slot2({{"active", true}})}});
	run(mixer.client, "audio.render", {{"frames", 64}});
	run(mixer.client, "transport.stop");
	run(mixer.client, "track.set", {{"track", mixer.trackId}, {"writeAutomation", false}});
	run(mixer.client, "transport.locate", {{"position", 0}});
	run(mixer.client, "audio.render", {{"frames", 256}}); // the switches go back while stopped
	run(mixer.client, "transport.play");
	run(mixer.client, "audio.render", {{"frames", 500}});
	const std::vector<float> output = mixer.output(884);
	size_t wrong = 0;
	for (size_t frame = 384; frame < output.size(); ++frame)
	{
		const size_t at = frame - 384;
		const double effect = at < 64 ? 0.0 : std::min(1.0, static_cast<double>(at - 64) / 240.0);
		if (std::abs(output[frame] - (sine()[frame] * ((1.0 - effect) + (effect * gain(-6.0))))) > 1e-6)
			++wrong;
	}
	CHECK(wrong == 0);
}

TEST_CASE("a direct routing switch on a second pass records every slot that can play",
	"[integration][direct-route-automation]")
{
	const int chosen = GENERATE(3, 1); // 1 is the stored slot already
	const bool parameter = GENERATE(false, true);
	Sends mixer;
	const ObjectId group = channelOf(run(mixer.client, "track.add", {{"type", "group"}}));
	mixer.set({{"directRouting",
		{{"routes", {{{"slot", 2}, {"destination", mixer.effect}}, {{"slot", 3}, {"destination", group}}}}}}});
	run(mixer.client, "track.set", {{"track", mixer.trackId}, {"timeBase", "linear"}});
	// What a first pass recorded: slot 2 from 300 to 700.
	for (const int number : {1, 2})
	{
		const Json lane =
			run(mixer.client, "automationLane.add", {{"track", mixer.trackId}, {"target", directRoute(number)}})
				.at("lane")
				.at("id");
		const double first = number == 1 ? 1.0 : 0.0;
		run(mixer.client, "automationPoint.add",
			{{"lane", lane},
				{"points",
					{{{"position", 0}, {"value", first}}, {{"position", 300}, {"value", 1.0 - first}},
						{{"position", 700}, {"value", first}}}}});
	}
	run(mixer.client, "track.set", {{"track", mixer.trackId}, {"writeAutomation", true}});
	run(mixer.client, "transport.play");
	run(mixer.client, "audio.render", {{"frames", 448}});
	if (parameter)
		run(mixer.client, "parameter.set", {{"channel", mixer.track}, {"target", directRoute(chosen)}, {"value", 1.0}});
	else
		mixer.set({{"directRouting", {{"routes", {{{"slot", chosen}, {"active", true}}}}}}});
	run(mixer.client, "transport.stop");
	for (const int number : {1, 2, 3})
	{
		INFO("slot " << number);
		CHECK(switchAt(mixer.client, mixer.trackId, number, 448.0) == (number == chosen ? 1.0 : 0.0));
	}
}

TEST_CASE("direct routing switches are recorded again after a locate", "[integration][direct-route-automation]")
{
	Sends mixer;
	mixer.set({{"directRouting", slot2({{"destination", mixer.effect}})}});
	run(mixer.client, "track.set", {{"track", mixer.trackId}, {"timeBase", "linear"}, {"writeAutomation", true}});
	run(mixer.client, "transport.play");
	run(mixer.client, "audio.render", {{"frames", 64}});
	run(mixer.client, "parameter.set",
		{{"channel", mixer.track}, {"target", directRoute(2)}, {"value", 1.0}, {"released", true}});
	run(mixer.client, "transport.locate", {{"position", 1024}});
	run(mixer.client, "audio.render", {{"frames", 64}});
	mixer.set({{"directRouting", {{"routes", {{{"slot", 1}, {"active", true}}}}}}});
	run(mixer.client, "transport.stop");
	CHECK(switchAt(mixer.client, mixer.trackId, 1, 1088.0) == 1.0);
	CHECK(switchAt(mixer.client, mixer.trackId, 2, 1088.0) == 0.0);
}

TEST_CASE("switch lanes that start during playback keep the gain of the slots that stay on",
	"[integration][direct-route-automation]")
{
	const bool summing = GENERATE(false, true);
	Sends mixer;
	run(mixer.client, "channel.set", {{"channel", mixer.effect}, {"volume", -6.0}});
	mixer.set({{"directRouting", slot2({{"destination", mixer.effect}})}});
	if (summing)
		mixer.set({{"directRouting", {{"summing", true}, {"routes", {{{"slot", 2}, {"active", true}}}}}}});
	run(mixer.client, "track.set", {{"track", mixer.trackId}, {"timeBase", "linear"}});
	run(mixer.client, "transport.play");
	run(mixer.client, "audio.render", {{"frames", 384}});
	// Lanes on for slot 2 and for slot 3, which has no destination and plays nothing.
	for (const int number : {2, 3})
	{
		const Json lane =
			run(mixer.client, "automationLane.add", {{"track", mixer.trackId}, {"target", directRoute(number)}})
				.at("lane")
				.at("id");
		run(mixer.client, "automationPoint.add", {{"lane", lane}, {"points", {{{"position", 0}, {"value", 1.0}}}}});
	}
	run(mixer.client, "audio.render", {{"frames", 616}});
	// Two slots on at once play both, without Summing Mode too.
	checkGain(mixer.output(1000),
		[summing](size_t frame)
		{
			double effect = 1.0;
			if (!summing)
				effect = frame < 384 ? 0.0 : std::min(1.0, static_cast<double>(frame - 384) / 240.0);
			return 1.0 + (effect * gain(-6.0));
		});
}

TEST_CASE("a first recorded mute or send switch plays back where it was made (#2990)", "[integration]")
{
	const std::string change = GENERATE("mute", "sendOn", "volume");
	const bool parameter = GENERATE(false, true);
	CAPTURE(change, parameter);
	Sends mixer;
	run(mixer.client, "channel.set", {{"channel", mixer.effect}, {"volume", -6.0}});
	mixer.set(sends(mixer.track, {{{"send", 1}, {"destination", mixer.effect}, {"on", false}, {"level", 0.0}}}));
	run(mixer.client, "track.set", {{"track", mixer.trackId}, {"timeBase", "linear"}, {"writeAutomation", true}});
	run(mixer.client, "transport.play");
	run(mixer.client, "audio.render", {{"frames", 128}});
	Json target = {{"type", change}};
	if (change == "sendOn")
		target["number"] = 1;
	const double value = change == "volume" ? -12.0 : 1.0;
	if (parameter)
		run(mixer.client, "parameter.set", {{"channel", mixer.track}, {"target", target}, {"value", value}});
	else if (change == "sendOn")
		mixer.set(sends(mixer.track, {{{"send", 1}, {"on", true}}}));
	else if (change == "mute")
		mixer.set({{"mute", true}});
	else
		mixer.set({{"volume", value}});
	run(mixer.client, "audio.render", {{"frames", 64}});
	run(mixer.client, "transport.stop");
	run(mixer.client, "track.set", {{"track", mixer.trackId}, {"writeAutomation", false}});
	run(mixer.client, "transport.locate", {{"position", 0}});
	run(mixer.client, "audio.render", {{"frames", 1024}}); // the strip goes back while stopped
	run(mixer.client, "transport.play");
	run(mixer.client, "audio.render", {{"frames", 1000}});
	constexpr size_t start = 128 + 64 + 1024;
	double after = 0.0; // muted
	if (change == "sendOn")
		after = 1.0 + gain(-6.0);
	if (change == "volume")
		after = gain(value);
	const std::vector<float> output = mixer.output(static_cast<int64_t>(start) + 1000);
	Sends plain; // the input's sine goes on while playback stops
	run(plain.client, "audio.render", {{"frames", start + 1000}});
	const std::vector<float> input = plain.output(static_cast<int64_t>(start) + 1000);
	size_t wrong = 0;
	for (size_t at = 0; at < 1000; ++at)
	{
		if (at >= 128 && at < 128 + 512)
			continue; // the change declicks
		if (std::abs(output[start + at] - (input[start + at] * (at < 128 ? 1.0 : after))) > 1e-6)
			++wrong;
	}
	CHECK(wrong == 0);
}

TEST_CASE("a linked channel records a switch that only turns off a slot it has no destination in (#2990)",
	"[integration][direct-route-automation]")
{
	Sends mixer;
	const ObjectId group = channelOf(run(mixer.client, "track.add", {{"type", "group"}}));
	const Json added = run(mixer.client, "track.add", {{"type", "audio"}});
	mixer.set({{"directRouting",
		{{"routes", {{{"slot", 2}, {"destination", mixer.effect}}, {{"slot", 3}, {"destination", group}}}}}}});
	run(mixer.client, "channel.set",
		{{"channel", channelOf(added)}, {"directRouting", {{"routes", {{{"slot", 3}, {"destination", group}}}}}}});
	run(mixer.client, "track.set", {{"track", trackOf(added)}, {"timeBase", "linear"}, {"writeAutomation", true}});
	run(mixer.client, "transport.play");
	run(mixer.client, "audio.render", {{"frames", 64}});
	const auto change = [&](Json routes)
	{ mixer.set({{"quickLink", {channelOf(added)}}, {"directRouting", {{"routes", std::move(routes)}}}}); };
	// A slot the linked channel can't switch to: it keeps its own, and records nothing.
	change({{{"slot", 2}, {"active", true}}});
	CHECK(run(mixer.client, "automationLane.list", {{"track", trackOf(added)}}).at("lanes").empty());
	change({{{"slot", 2}, {"active", false}}, {{"slot", 3}, {"active", true}}});
	run(mixer.client, "transport.stop");
	CHECK(routesOf(mixer.client, channelOf(added))[2].at("active") == true);
	CHECK(switches(mixer.client, trackOf(added), 1) == std::vector<double>{1.0, 0.0});
	CHECK(switches(mixer.client, trackOf(added), 3) == std::vector<double>{0.0, 1.0});
}
