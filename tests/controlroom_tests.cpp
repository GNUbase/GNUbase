// SPDX-License-Identifier: GPL-3.0-or-later
// The control room (#191, reference manual pp. 520-532, docs/features/control-room.md): its monitors, phones, external
// inputs, talkback and cue channels, rendered offline sample by sample, and its commands.
#include "engine/audio/controlroom.h"
#include "engine/document/document.h"
#include "engine/engine.h"
#include "platform/audio/device.h"
#include "testutils/heldjob.h"
#include "testutils/testutils.h"

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <map>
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

	// The amplitude of the sine at frequency in samples that start at the frame from, which the dummy device's inputs
	// all carry: exactly the device's level, split between them, when they are whole periods of it.
	double amplitude(const std::vector<float>& samples, int64_t from, double frequency)
	{
		double sine = 0.0;
		double cosine = 0.0;
		for (size_t i = 0; i < samples.size(); ++i)
		{
			const double phase = 2.0 * 3.14159265358979323846 * frequency *
				static_cast<double>(from + static_cast<int64_t>(i)) / 48000.0;
			sine += samples[i] * std::sin(phase);
			cosine += samples[i] * std::cos(phase);
		}
		return 2.0 * std::sqrt((sine * sine) + (cosine * cosine)) / static_cast<double>(samples.size());
	}

	// The phase of the sine at frequency in those samples, in degrees from -180 to 180: what a filter turned it by.
	double turned(const std::vector<float>& samples, int64_t from, double frequency)
	{
		double sine = 0.0;
		double cosine = 0.0;
		for (size_t i = 0; i < samples.size(); ++i)
		{
			const double phase = 2.0 * 3.14159265358979323846 * frequency *
				static_cast<double>(from + static_cast<int64_t>(i)) / 48000.0;
			sine += samples[i] * std::sin(phase);
			cosine += samples[i] * std::cos(phase);
		}
		return std::atan2(cosine, sine) * 180.0 / 3.14159265358979323846;
	}

	// An audio track that monitors a sine from the dummy device's inputs, at -6 dB into the main mix on outputs 1 and
	// 2, with a control room that has a stereo monitor on outputs 3 and 4.
	class Studio
	{
	public:
		// captureSeconds: how much of the outputs the dummy device keeps captured for audio.capture.
		explicit Studio(double captureSeconds = 1.0)
		{
			run(client, "audio.setDevice",
				{{"blockSize", g_block}, {"inputChannels", 3}, {"outputChannels", 8},
					{"captureSeconds", captureSeconds},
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

		void render() { render(g_block); }

		void render(int64_t frames)
		{
			run(client, "audio.render", {{"frames", frames}});
			end += frames;
		}

		// The device input's samples from from to to, which every output that plays an input carries.
		static std::vector<float> sine(int64_t from, int64_t to, double frequency = 441.0)
		{
			std::vector<float> samples;
			for (int64_t i = from; i < to; ++i)
				samples.push_back(static_cast<float>(
					0.5 * std::sin(2.0 * 3.14159265358979323846 * frequency * static_cast<double>(i) / 48000.0)));
			return samples;
		}

		std::vector<float> capture(int output, int64_t from, int64_t to)
		{
			return run(client, "audio.capture", {{"channel", output - 1}, {"start", from}, {"frames", to - from}})
				.at("samples")
				.get<std::vector<float>>();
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

		std::vector<float> capture(int output) { return capture(output, end - g_block, end); }

		Engine engine;
		Client client{engine};
		ObjectId track = 0;
		int64_t end = 0;

	private:
		std::vector<float> sine() const { return sine(end - g_block, end); }
	};

	// A surround main mix whose speakers all carry the same sine, and a control room whose monitor plays it on
	// outputs after the main mix's own: 5.1 on outputs 1 to 6 and the monitor's from 7 on unless another format is
	// asked for.
	class SurroundStudio
	{
	public:
		SurroundStudio(const std::string& monitorFormat, int monitorChannels, const std::string& mainFormat = "5.1",
			double frequency = 441.0)
			: m_frequency(frequency), m_main(formatFromName(mainFormat).value_or(ChannelFormat::Surround51))
		{
			const int main = channelCount(m_main);
			Json inputs = Json::array();
			Json outputs = Json::array();
			for (int c = 1; c <= main; ++c)
			{
				inputs.push_back("Input " + std::to_string(c));
				outputs.push_back("Output " + std::to_string(c));
			}
			run(client, "audio.setDevice",
				{{"blockSize", g_block}, {"inputChannels", main}, {"outputChannels", 2 * main}, {"captureSeconds", 1},
					{"input", {{"processor", "sine"}, {"parameters", {{"Frequency", frequency}, {"Level", 0.5}}}}}});
			const Json input = run(
				client, "bus.add", {{"direction", "input"}, {"name", "In"}, {"format", mainFormat}, {"ports", inputs}});
			m_input = input.at("bus").at("id").get<ObjectId>();
			const Json bus = run(client, "bus.add",
				{{"direction", "output"}, {"name", "Room"}, {"format", mainFormat}, {"ports", outputs}});
			run(client, "bus.set", {{"bus", bus.at("bus").at("id")}, {"mainMix", true}});
			const Json track = run(client, "track.add", {{"type", "audio"}, {"format", mainFormat}});
			run(client, "channel.set",
				{{"channel", track.at("channel").at("id")}, {"input", input.at("bus").at("id")}, {"monitor", true}});
			Json ports = Json::array();
			for (int c = 0; c < monitorChannels; ++c)
				ports.push_back("Output " + std::to_string(main + 1 + c));
			run(client, "controlRoom.addChannel", {{"type", "monitor"}, {"format", monitorFormat}, {"ports", ports}});
			run(client, "controlRoom.set", {{"enabled", true}});
			render();
			render();
		}

		Json set(Json parameters) { return run(client, "controlRoom.set", std::move(parameters)); }
		Json setChannel(Json parameters) { return run(client, "controlRoom.setChannel", std::move(parameters)); }

		// The main mix's channels that carry the device's input, by speaker name: the other channels have no port, so
		// that a signal in one speaker alone is heard.
		void playsInputs(const std::vector<std::string>& carriers)
		{
			Json ports = Json::array();
			const std::vector<Speaker>& layout = speakers(m_main);
			for (size_t c = 0; c < layout.size(); ++c)
			{
				const bool carries =
					std::find(carriers.begin(), carriers.end(), speakerName(layout[c])) != carriers.end();
				ports.push_back(carries ? "Input " + std::to_string(c + 1) : "");
			}
			run(client, "bus.set", {{"bus", m_input}, {"ports", ports}});
		}

		void render(int64_t frames = g_block)
		{
			run(client, "audio.render", {{"frames", frames}});
			end += frames;
		}

		std::vector<float> capture(int output, int64_t from, int64_t to)
		{
			return run(client, "audio.capture", {{"channel", output - 1}, {"start", from}, {"frames", to - from}})
				.at("samples")
				.get<std::vector<float>>();
		}

		// Renders a block in which gains may glide, then checks the next one: each output (from 1) plays the device's
		// input at the gain.
		void plays(const std::vector<std::pair<int, double>>& gains)
		{
			render();
			render();
			const std::vector<float> input = Studio::sine(end - g_block, end, m_frequency);
			for (const auto& [output, expected] : gains)
			{
				INFO("output " << output << " at " << expected);
				const std::vector<float> samples = capture(output, end - g_block, end);
				size_t wrong = 0;
				for (size_t i = 0; i < samples.size(); ++i)
					wrong += std::abs(samples[i] - (input[i] * expected)) > 1e-5 ? 1 : 0;
				CHECK(wrong == 0);
			}
		}

		Engine engine;
		Client client{engine};
		int64_t end = 0;

	private:
		double m_frequency = 441.0;
		ChannelFormat m_main = ChannelFormat::Surround51;
		ObjectId m_input = 0;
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

TEST_CASE("Use Reference Level keeps the control room's level at the reference level while it is on", "[integration]")
{
	Studio studio;
	const double mix = gain(-6.0);
	const auto room = [&] { return studio.set(Json::object()); };
	studio.set({{"referenceLevel", -12.0}});
	studio.set({{"reference", true}});
	// The switch sets the level, and the control room plays at it.
	CHECK(room().at("reference") == true);
	CHECK(room().at("level") == -12.0);
	studio.plays({{3, mix * gain(-12.0)}});

	// A change of the reference level moves the level while the switch is on.
	studio.set({{"referenceLevel", -20.0}});
	CHECK(room().at("level") == -20.0);
	studio.plays({{3, mix * gain(-20.0)}});

	// A level of its own switches the reference level off, and the level keeps what it was set to.
	studio.set({{"level", -4.0}});
	CHECK(room().at("reference") == false);
	CHECK(room().at("level") == -4.0);
	studio.plays({{3, mix * gain(-4.0)}});
	studio.set({{"referenceLevel", -30.0}});
	CHECK(room().at("level") == -4.0);

	// Switched on again it plays the reference level, with the dim on top of it, and it is the user's, so the
	// setting keeps it.
	studio.set({{"reference", true}});
	CHECK(run(studio.client, "settings.get", {{"key", "audio.controlRoom"}}).at("value").at("reference") == true);
	studio.set({{"dim", true}, {"dimLevel", -20.0}});
	studio.plays({{3, mix * gain(-30.0) * gain(-20.0)}});

	// Switched off, the level stays the last reference level.
	CHECK(studio.set({{"reference", false}}).at("level") == -30.0);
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

TEST_CASE("the metronome click plays on the control room channel, the phones and the cue channels", "[integration]")
{
	Studio studio(12.0); // the dummy device keeps 12 s captured: the test renders about 10.5 s
	run(studio.client, "transport.set", {{"metronome", true}});
	run(studio.client, "controlRoom.addChannel", {{"type", "external"}, {"ports", {"Input 1", "Input 2"}}});
	run(studio.client, "cue.add", {{"format", "stereo"}, {"ports", {"Output 5", "Output 6"}}});
	run(studio.client, "controlRoom.addChannel", {{"type", "phones"}, {"ports", {"Output 7", "Output 8"}}});
	// They all play the external input, so what they add to it is the click alone.
	studio.set({{"source", "external1"}, {"level", 0.0}, {"click", true}, {"clickLevel", 0.0}, {"clickPan", 0.0}});
	studio.setChannel({{"type", "phones"}, {"source", "external1"}, {"level", 0.0}, {"click", true},
		{"clickLevel", 0.0}, {"clickPan", 0.0}});
	studio.setChannel({{"type", "cue"}, {"number", 1}, {"source", "external1"}, {"level", 0.0}, {"click", true},
		{"clickLevel", 0.0}, {"clickPan", 0.0}});
	studio.render(); // the sources and the click glide in over this block
	run(studio.client, "transport.play");

	constexpr int64_t beatFrames = 24000; // a beat at 120 bpm and 48 kHz
	// What an output carries besides the input it plays: the click.
	const auto clickOf = [&](int output, int64_t from, int64_t to)
	{
		const std::vector<float> samples = studio.capture(output, from, to);
		const std::vector<float> sine = Studio::sine(from, to);
		std::vector<float> click;
		click.reserve(samples.size());
		for (size_t i = 0; i < samples.size(); ++i)
			click.push_back(samples[i] - sine[i]);
		return click;
	};
	const auto sounding = [](const std::vector<float>& click)
	{
		size_t count = 0;
		for (const float sample : click)
			count += std::abs(sample) > 1e-3 ? 1 : 0;
		return count;
	};
	// Renders one beat, in which the beat's click starts, and returns the click on the given outputs.
	const auto beat = [&](const std::vector<int>& outputs)
	{
		studio.render(beatFrames);
		std::map<int, std::vector<float>> result;
		for (const int output : outputs)
			result[output] = clickOf(output, studio.end - beatFrames, studio.end);
		return result;
	};

	// At 0 dB, centered: both sides of every output carry the same click.
	const auto first = beat({3, 4, 5, 6, 7, 8});
	REQUIRE(sounding(first.at(3)) > 100);
	for (size_t i = 0; i < first.at(3).size(); ++i)
		CHECK(std::abs(first.at(3)[i] - first.at(4)[i]) < 1e-5); // centered
	for (const int output : {5, 6, 7, 8})
	{
		CHECK(sounding(first.at(output)) > 100);
		for (size_t i = 0; i < first.at(3).size(); ++i)
			CHECK(std::abs(first.at(output)[i] - first.at(3)[i]) < 1e-5); // the same click everywhere
	}

	// A graph rebuild while the click plays: the click still comes from the click bus of the graph that plays, so
	// the next bar's first beat is the first one again, sample for sample. The rest of the bar keeps the beats
	// aligned.
	studio.engine.renderAcrossNextGraph(static_cast<uint64_t>(g_block));
	run(studio.client, "track.add", {{"type", "audio"}});
	studio.end += g_block;
	studio.render((4 * beatFrames) - g_block);

	// The bar's first beat clicks with accent 1 again every four beats, so skipping three beats compares the next
	// capture with the first one like with like. Skips without capturing them.
	const auto bar = [&](int beats)
	{
		for (int i = 0; i < beats; ++i)
			studio.render(beatFrames);
	};

	// At -6 dB the click is at that gain.
	studio.set({{"clickLevel", -6.0}});
	studio.setChannel({{"type", "phones"}, {"clickLevel", -6.0}});
	studio.setChannel({{"type", "cue"}, {"number", 1}, {"clickLevel", -6.0}});
	bar(3); // the glide and the other beats' accents
	const auto halved = beat({3})[3];
	REQUIRE(halved.size() == first.at(3).size());
	for (size_t i = 0; i < halved.size(); ++i)
		CHECK(std::abs(halved[i] - (gain(-6.0) * first.at(3)[i])) < 1e-4);

	// Panned right, only the right side carries it, at full gain where centered each side is -3 dB.
	studio.set({{"clickLevel", 0.0}, {"clickPan", 1.0}});
	studio.setChannel({{"type", "phones"}, {"clickLevel", 0.0}, {"clickPan", 1.0}});
	studio.setChannel({{"type", "cue"}, {"number", 1}, {"clickLevel", 0.0}, {"clickPan", 1.0}});
	bar(3);
	const auto panned = beat({3, 4});
	const double centerLeft = panGains(PanLaw::Minus3, 0.0).first;
	CHECK(sounding(panned.at(4)) > 100);
	REQUIRE(panned.at(3).size() == first.at(3).size());
	for (size_t i = 0; i < panned.at(3).size(); ++i)
	{
		CHECK(std::abs(panned.at(3)[i]) < 1e-4); // hard right
		CHECK(std::abs(panned.at(4)[i] - (first.at(3)[i] / centerLeft)) < 1e-4);
	}

	// Moving the pan glides its two gains over the block instead of jumping: the next bar's first beat's click
	// starts in the block the pan glides over, from hard right to centered.
	bar(3);
	studio.set({{"clickPan", 0.0}});
	studio.render(); // the block the pan glides over, in which the bar's first click starts
	const auto glideL = clickOf(3, studio.end - g_block, studio.end);
	const auto glideR = clickOf(4, studio.end - g_block, studio.end);
	REQUIRE(glideL.size() == static_cast<size_t>(g_block));
	for (size_t i = 0; i < glideL.size(); ++i)
	{
		const double step = static_cast<double>(i + 1) / static_cast<double>(g_block);
		CHECK(std::abs(glideL[i] - (first.at(3)[i] * step)) < 1e-5); // left: 0 up to center
		CHECK(std::abs(glideR[i] - (first.at(4)[i] * (1.0 + ((centerLeft - 1.0) * step)) / centerLeft)) < 1e-5);
	}
	studio.render(beatFrames - g_block); // the rest of the beat

	// Off: nothing is added.
	studio.set({{"click", false}});
	studio.setChannel({{"type", "phones"}, {"click", false}});
	studio.setChannel({{"type", "cue"}, {"number", 1}, {"click", false}});
	bar(3);
	const auto off = beat({3, 4, 5, 6, 7, 8});
	for (const auto& [output, click] : off)
		CHECK(sounding(click) == 0);

	run(studio.client, "transport.stop");
}

TEST_CASE("the control room's click is as late as the mix when the project has latency", "[integration]")
{
	Engine engine;
	Client client{engine};
	run(client, "audio.setDevice",
		{{"blockSize", g_block}, {"inputChannels", 0}, {"outputChannels", 8}, {"captureSeconds", 2}});
	// The main mix bus with the limiter's 48 samples (1 ms) of look-ahead latency: the mix's only signal is the
	// click, which the bus delays with everything else.
	constexpr int64_t latency = 48;
	ObjectId main = 0;
	const Json project = run(client, "project.get");
	for (const Json& bus : project.at("busses"))
		if (bus.at("mainMix") == true)
			main = bus.at("id").get<ObjectId>();
	REQUIRE(main != 0);
	gnubase::test::waitForPlugin(
		client, run(client, "plugin.insert", {{"channel", main}, {"plugin", "builtin:limiter"}}).at("slot").at("id"));
	run(client, "controlRoom.addChannel", {{"type", "monitor"}, {"ports", {"Output 3", "Output 4"}}});
	run(client, "controlRoom.set",
		{{"enabled", true}, {"listen", false}, {"source", "mix"}, {"level", 0.0}, {"click", true}, {"clickLevel", 0.0},
			{"clickPan", 0.0}});
	run(client, "transport.set", {{"metronome", true}});
	int64_t end = 0;
	const auto render = [&](int64_t frames)
	{
		run(client, "audio.render", {{"frames", frames}});
		end += frames;
	};
	render(g_block);
	render(g_block); // the control room glides in
	run(client, "transport.play");
	render(2 * static_cast<int64_t>(24000)); // two beats

	const auto mix = run(client, "audio.capture", {{"channel", 0}, {"start", 0}, {"frames", end}})
						 .at("samples")
						 .get<std::vector<float>>();
	const auto room = run(client, "audio.capture", {{"channel", 2}, {"start", 0}, {"frames", end}})
						  .at("samples")
						  .get<std::vector<float>>();
	REQUIRE(mix.size() == room.size());
	// What the control room adds to the mix it plays is its own click (the mix's bus carries the click too).
	std::vector<float> ownClick(mix.size());
	for (size_t i = 0; i < mix.size(); ++i)
		ownClick[i] = room[i] - mix[i];
	const auto onsetOf = [](const std::vector<float>& audio)
	{
		for (size_t i = 0; i < audio.size(); ++i)
			if (std::abs(audio[i]) > 1e-3f)
				return static_cast<int64_t>(i);
		return static_cast<int64_t>(-1);
	};
	// The click on the control room channel starts where the one on the main mix's ports starts: both are as late as
	// the insert's latency, not straight from the metronome's node.
	const int64_t own = onsetOf(ownClick);
	const int64_t onMix = onsetOf(mix);
	REQUIRE(own >= 0);
	REQUIRE(onMix >= 0);
	CHECK(own == onMix);
	CHECK(onMix >= (2 * g_block) + latency); // the beat's click plus the insert's latency, not just the beat's
	run(client, "transport.stop");
}

TEST_CASE(
	"the listen bus hears a listening channel after its fader and pan (AFL) or before them (PFL)", "[integration]")
{
	Studio studio;
	run(studio.client, "channel.set", {{"channel", studio.track}, {"listen", true}, {"volume", -60.0}});
	run(studio.client, "settings.set", {{"key", "audio.listenLevel"}, {"value", 0.0}});
	studio.set({{"level", 0.0}}); // the control room channel plays the listen bus at 0 dB
	studio.render(512);           // the fader glides to -60 dB over 5 ms
	const double faded = gain(-60.0);

	// AFL, the default: the channel's output after its fader, which is silent with the fader down.
	CHECK(studio.set(Json::object()).at("listenMode") == "afl");
	studio.plays({{1, faded}, {2, faded}, {3, faded}, {4, faded}});

	// PFL: the channel's pre-fader tap, before the fader and pan.
	studio.set({{"listenMode", "pfl"}});
	studio.plays({{1, faded}, {2, faded}, {3, 1.0}, {4, 1.0}});

	// Back to AFL, and the phones hear it too when they listen.
	studio.set({{"listenMode", "afl"}});
	studio.plays({{3, faded}, {4, faded}});
	run(studio.client, "controlRoom.addChannel", {{"type", "phones"}, {"ports", {"Output 7", "Output 8"}}});
	studio.setChannel({{"type", "phones"}, {"listen", true}, {"level", 0.0}});
	studio.plays({{3, faded}, {7, faded}, {8, faded}});
	studio.set({{"listenMode", "pfl"}});
	studio.plays({{3, 1.0}, {7, 1.0}, {8, 1.0}});

	// Disabled, the listen mode is AFL whatever it says: everything plays as if there were no control room, so the
	// listening channel is heard after its fader on the main mix's own ports.
	studio.set({{"enabled", false}});
	studio.plays({{1, faded}, {2, faded}});
	// Enabled again, PFL is back.
	studio.set({{"enabled", true}});
	studio.plays({{1, faded}, {2, faded}, {3, 1.0}, {7, 1.0}, {8, 1.0}});
}

TEST_CASE("the control room's signal meter and its sources' indicators read in meter.get", "[integration]")
{
	Studio studio;
	const double mix = gain(-6.0);
	run(studio.client, "controlRoom.addChannel", {{"type", "external"}, {"ports", {"Input 1", "Input 2"}}});
	run(studio.client, "cue.add", {{"format", "stereo"}, {"ports", {"Output 5", "Output 6"}}});
	run(studio.client, "channel.set",
		{{"channel", studio.track}, {"cueSends", {{{"cue", 1}, {"on", true}, {"level", -6.0}}}}});

	// Disabled, there are no meters.
	studio.set({{"enabled", false}});
	CHECK(run(studio.client, "meter.get").at("controlRoom").is_null());
	studio.set({{"enabled", true}});

	run(studio.client, "meter.reset", {{"meters", "controlRoom"}});
	studio.render(9600);
	const Json room = run(studio.client, "meter.get").at("controlRoom");
	REQUIRE(room.at("channel").at("peak").size() == 2);
	// The signal meter shows what the control room channel plays: the mix at its level.
	CHECK(std::abs(room.at("channel").at("peak")[0].get<double>() - (20.0 * std::log10(0.5 * mix))) < 0.1);
	CHECK(room.at("channel").at("peakMax")[0].get<double>() >= room.at("channel").at("peak")[0].get<double>() - 0.01);
	// The sources' indicators: the mix, the cue mix and the external input carry signal, the others don't.
	const Json& sources = room.at("sources");
	REQUIRE(sources.size() == 1 + g_maxCueMixes + ControlRoomRouting::g_externals);
	const auto peakOf = [&sources](const std::string& name)
	{
		for (const Json& source : sources)
			if (source.at("source") == name)
				return source.at("peak");
		throw std::runtime_error("no source " + name);
	};
	CHECK(peakOf("mix").is_number());
	CHECK(std::abs(peakOf("cue1").get<double>() - (20.0 * std::log10(0.5 * gain(-12.0)))) < 0.1);
	CHECK(std::abs(peakOf("external1").get<double>() - (20.0 * std::log10(0.5))) < 0.1);
	CHECK(peakOf("cue2").is_null());
	CHECK(peakOf("external2").is_null());

	// meter.reset "controlRoom" starts the maxima and the indicators over.
	studio.render(9600);
	REQUIRE(run(studio.client, "meter.get").at("controlRoom").at("channel").at("peakMax")[0].is_number());
	run(studio.client, "meter.reset", {{"meters", "controlRoom"}});
	studio.render(9600);
	const Json reset = run(studio.client, "meter.get").at("controlRoom");
	CHECK(std::abs(reset.at("channel").at("peakMax")[0].get<double>() -
			  reset.at("channel").at("peak")[0].get<double>()) < 0.1);
}

TEST_CASE(
	"the control room's click, listen mode and talk hold belong to the user and survive a restart", "[integration]")
{
	const gnubase::test::TempDir dir;
	{
		Engine engine(gnubase::audio::makeBackends(), dir.path());
		Client client(engine);
		const Json fresh = run(client, "controlRoom.get");
		CHECK(fresh.at("click") == false);
		CHECK(fresh.at("clickLevel") == 0.0);
		CHECK(fresh.at("clickPan") == 0.0);
		CHECK(fresh.at("listenMode") == "afl");
		CHECK(fresh.at("cues").at("1").at("click") == false);

		CHECK_THAT(reject(client, "controlRoom.set", {{"clickLevel", 7.0}}), ContainsSubstring("clickLevel"));
		CHECK_THAT(reject(client, "controlRoom.set", {{"clickPan", 2.0}}), ContainsSubstring("clickPan"));
		CHECK_THAT(reject(client, "controlRoom.set", {{"listenMode", "middle"}}), ContainsSubstring("listenMode"));
		run(client, "controlRoom.addChannel", {{"type", "monitor"}});
		run(client, "controlRoom.addChannel", {{"type", "phones"}});
		CHECK_THAT(reject(client, "controlRoom.setChannel", {{"type", "monitor"}, {"click", true}}),
			ContainsSubstring("has no click"));
		CHECK_THAT(reject(client, "controlRoom.setChannel", {{"type", "cue"}, {"clickLevel", 7.0}}),
			ContainsSubstring("clickLevel"));
		const Json room = run(client, "controlRoom.set",
			{{"enabled", true}, {"click", true}, {"clickLevel", -3.0}, {"clickPan", 0.5}, {"listenMode", "pfl"}});
		CHECK(room.at("click") == true);
		CHECK(room.at("listenMode") == "pfl");
		const Json phones = run(client, "controlRoom.setChannel",
			{{"type", "phones"}, {"click", true}, {"clickLevel", -12.0}, {"clickPan", -1.0}});
		CHECK(phones.at("phones")[0].at("clickPan") == -1.0);
		run(client, "controlRoom.setChannel", {{"type", "cue"}, {"number", 3}, {"click", true}});
		CHECK(run(client, "controlRoom.get").at("cues").at("3").at("click") == true);
		run(client, "settings.set", {{"key", "ui.talkHold"}, {"value", 2.0}});
	}
	Engine engine(gnubase::audio::makeBackends(), dir.path());
	Client client(engine);
	const Json room = run(client, "controlRoom.get");
	CHECK(room.at("enabled") == true);
	CHECK(room.at("click") == true);
	CHECK(room.at("clickLevel") == -3.0);
	CHECK(room.at("clickPan") == 0.5);
	CHECK(room.at("listenMode") == "pfl");
	CHECK(room.at("phones")[0].at("click") == true);
	CHECK(room.at("phones")[0].at("clickLevel") == -12.0);
	CHECK(room.at("cues").at("3").at("click") == true);
	CHECK(run(client, "settings.get", {{"key", "ui.talkHold"}}).at("value") == 2.0);
}

TEST_CASE("the control room's speaker solos hear the chosen speakers of the 5.1 main mix", "[integration]")
{
	SurroundStudio studio("5.1", 6);
	// Without a solo the monitor plays all six speakers of the main mix, and so does the main mix itself.
	studio.plays({{1, 1.0}, {7, 1.0}, {8, 1.0}, {9, 1.0}, {10, 1.0}, {11, 1.0}, {12, 1.0}});
	// Left and right.
	studio.set({{"soloLeftRight", true}});
	studio.plays({{1, 1.0}, {7, 1.0}, {8, 1.0}, {9, 0.0}, {10, 0.0}, {11, 0.0}, {12, 0.0}});
	// Front channels: left, right and center.
	studio.set({{"soloLeftRight", false}, {"soloFront", true}});
	studio.plays({{7, 1.0}, {8, 1.0}, {9, 1.0}, {10, 0.0}, {11, 0.0}, {12, 0.0}});
	// Surround: left and right surround (5.1 has no sides).
	studio.set({{"soloFront", false}, {"soloSurround", true}});
	studio.plays({{7, 0.0}, {8, 0.0}, {9, 0.0}, {10, 0.0}, {11, 1.0}, {12, 1.0}});
	// LFE alone, and with left and right: the solos add up.
	studio.set({{"soloSurround", false}, {"soloLfe", true}});
	studio.plays({{7, 0.0}, {8, 0.0}, {9, 0.0}, {10, 1.0}, {11, 0.0}, {12, 0.0}});
	studio.set({{"soloLeftRight", true}});
	studio.plays({{7, 1.0}, {8, 1.0}, {9, 0.0}, {10, 1.0}, {11, 0.0}, {12, 0.0}});
	// Listen to the soloed speakers on the center channel: left and right add up there, the rest is silent.
	studio.set({{"soloLfe", false}, {"soloCenter", true}});
	studio.plays({{7, 0.0}, {8, 0.0}, {9, 2.0}, {10, 0.0}, {11, 0.0}, {12, 0.0}});
	// Listen to the surround channels on the front channels: each folds to the front speaker on its side at -6.02 dB.
	studio.set({{"soloLeftRight", false}, {"soloCenter", false}, {"soloSurround", false}, {"soloSurroundFront", true}});
	studio.plays({{7, 0.5}, {8, 0.5}, {9, 0.0}, {10, 0.0}, {11, 0.0}, {12, 0.0}});
	// Off again, all six speakers are back.
	studio.set({{"soloSurroundFront", false}});
	studio.plays({{7, 1.0}, {8, 1.0}, {9, 1.0}, {10, 1.0}, {11, 1.0}, {12, 1.0}});
}

TEST_CASE("a monitor's downmix preset sets the levels of the downmixed channels", "[integration]")
{
	SurroundStudio studio("stereo", 2);
	const double mid = std::sqrt(0.5);
	const auto left = [&](const Json& downmix)
	{
		const double center = gain(downmix.value("centerLevel", 0.0));
		const double lfe = gain(downmix.value("lfeLevel", 0.0));
		const double surround = gain(downmix.value("surroundLevel", 0.0));
		const double global = gain(downmix.value("gain", 0.0));
		return global * (1.0 + (mid * center) + (mid * lfe) + (0.5 * surround));
	};
	studio.plays({{1, 1.0}, {2, 1.0}, {7, left(Json::object())}, {8, left(Json::object())}});
	Json downmix = {{"centerLevel", -6.0}, {"lfeLevel", -12.0}, {"surroundLevel", -24.0}, {"gain", -3.0}};
	Json room = studio.setChannel({{"type", "monitor"}, {"number", 1}, {"downmix", downmix}});
	CHECK(room.at("monitors")[0].at("downmixPresets")[0].at("centerLevel") == -6.0);
	CHECK(room.at("monitors")[0].at("downmixPresets")[0].at("gain") == -3.0);
	studio.plays({{1, 1.0}, {7, left(downmix)}, {8, left(downmix)}});
	// A partial change keeps the other levels.
	room = studio.setChannel({{"type", "monitor"}, {"number", 1}, {"downmix", {{"centerLevel", 0.0}}}});
	downmix["centerLevel"] = 0.0;
	CHECK(room.at("monitors")[0].at("downmixPresets")[0].at("lfeLevel") == -12.0);
	CHECK(room.at("monitors")[0].at("downmixPresets")[0].at("surroundLevel") == -24.0);
	studio.plays({{7, left(downmix)}, {8, left(downmix)}});
}

TEST_CASE("a monitor's downmix preset sets the levels of the side and top channels on their own", "[integration]")
{
	SurroundStudio studio("7.1.4", 12, "7.1.4");
	// 7.1.4 plays one to one on the monitor, its speakers L R C LFE Ls Rs Sl Sr Tfl Tfr Tbl Tbr on outputs 13 to 24.
	const auto levels = [](double side, double top, double surround, double global)
	{
		std::vector<std::pair<int, double>> gains;
		for (int output = 1; output <= 12; ++output)
			gains.emplace_back(output, 1.0); // the main mix itself, as it is
		gains.insert(gains.end(),
			{{13, global}, {14, global}, {15, global}, {16, global}, {17, surround * global}, {18, surround * global},
				{19, side * global}, {20, side * global}, {21, top * global}, {22, top * global}, {23, top * global},
				{24, top * global}});
		return gains;
	};
	studio.plays(levels(1.0, 1.0, 1.0, 1.0));
	const double side = gain(-6.0);
	const double top = gain(-12.0);
	Json room = studio.setChannel(
		{{"type", "monitor"}, {"number", 1}, {"downmix", {{"sideLevel", -6.0}, {"topLevel", -12.0}}}});
	CHECK(room.at("monitors")[0].at("downmixPresets")[0].at("sideLevel") == -6.0);
	CHECK(room.at("monitors")[0].at("downmixPresets")[0].at("topLevel") == -12.0);
	// The side level moves the side channels alone, the top level the top ones: Ls and Rs stay as they are.
	studio.plays(levels(side, top, 1.0, 1.0));
	// The surround level and the global gain leave the levels of the side and the top channels as they are.
	room = studio.setChannel(
		{{"type", "monitor"}, {"number", 1}, {"downmix", {{"surroundLevel", -24.0}, {"gain", -6.0}}}});
	CHECK(room.at("monitors")[0].at("downmixPresets")[0].at("sideLevel") == -6.0);
	studio.plays(levels(side, top, gain(-24.0), gain(-6.0)));
}

TEST_CASE("a monitor's downmix preset plays its output configuration on the monitor's own speakers", "[integration]")
{
	SurroundStudio studio("5.1", 6);
	const double mid = std::sqrt(0.5);
	const double folded = 1.0 + mid + mid + 0.5;
	Json room = studio.setChannel({{"type", "monitor"}, {"number", 1}, {"downmix", {{"format", "stereo"}}}});
	CHECK(room.at("monitors")[0].at("format") == "5.1");
	CHECK(room.at("monitors")[0].at("ports").size() == 6);
	CHECK(room.at("monitors")[0].at("downmixPresets")[0].at("format") == "stereo");
	studio.plays({{1, 1.0}, {2, 1.0}, {3, 1.0}, {4, 1.0}, {5, 1.0}, {6, 1.0}, {7, folded}, {8, folded}, {9, 0.0},
		{10, 0.0}, {11, 0.0}, {12, 0.0}});
	studio.setChannel({{"type", "monitor"}, {"number", 1}, {"downmix", {{"gain", -6.0}}}});
	studio.plays({{7, folded * gain(-6.0)}, {8, folded * gain(-6.0)}, {9, 0.0}});
}

TEST_CASE("a monitor's downmix preset converts speakers the monitor lacks as the busses do", "[integration]")
{
	// A stereo main mix with the Mono output configuration plays the same on both sides of a stereo monitor.
	{
		Studio studio;
		const double mix = gain(-6.0);
		studio.setChannel({{"type", "monitor"}, {"number", 1}, {"downmix", {{"format", "mono"}}}});
		const double mono = 2.0 * std::sqrt(0.5) * gain(-3.0) * mix;
		studio.plays({{1, mix}, {2, mix}, {3, mono}, {4, mono}});
	}
	// A 5.1 main mix with the LRC output configuration keeps the center on a stereo monitor, folded into L and R.
	{
		SurroundStudio studio("stereo", 2);
		const double mid = std::sqrt(0.5);
		studio.setChannel({{"type", "monitor"}, {"number", 1}, {"downmix", {{"format", "LRC"}}}});
		const double folded = 1.0 + 0.5 + mid + mid;
		studio.plays({{7, folded}, {8, folded}});
	}
}

TEST_CASE("a monitor's downmix preset follows the monitor's format until one is chosen", "[integration]")
{
	SurroundStudio studio("stereo", 2);
	const Json added = run(studio.client, "controlRoom.get");
	CHECK(!added.at("monitors")[0].at("downmixPresets")[0].contains("format"));
	// The monitor is added as stereo and then set to 5.1: its preset follows, so all six speakers play.
	Json ports = Json::array();
	for (int c = 0; c < 6; ++c)
		ports.push_back("Output " + std::to_string(7 + c));
	const Json room = studio.setChannel({{"type", "monitor"}, {"number", 1}, {"format", "5.1"}, {"ports", ports}});
	CHECK(room.at("monitors")[0].at("format") == "5.1");
	CHECK(!room.at("monitors")[0].at("downmixPresets")[0].contains("format"));
	studio.plays({{7, 1.0}, {8, 1.0}, {9, 1.0}, {10, 1.0}, {11, 1.0}, {12, 1.0}});
	// Once chosen, the preset keeps its format.
	const double mid = std::sqrt(0.5);
	const double folded = 1.0 + 0.5 + mid + mid;
	studio.setChannel({{"type", "monitor"}, {"number", 1}, {"downmix", {{"format", "stereo"}}}});
	studio.plays({{7, folded}, {8, folded}, {9, 0.0}, {10, 0.0}, {11, 0.0}, {12, 0.0}});
}

TEST_CASE("a monitor keeps several downmix presets and plays the one selected", "[integration]")
{
	SurroundStudio studio("stereo", 2);
	const double mid = std::sqrt(0.5);
	const double folded = 1.0 + 0.5 + mid + mid; // the 5.1 main mix on a stereo monitor
	Json room = run(studio.client, "controlRoom.get");
	CHECK(room.at("monitors")[0].at("downmixPreset") == 1);
	CHECK(room.at("monitors")[0].at("downmixPresets").size() == 1);
	CHECK(!room.at("monitors")[0].at("downmixPresets")[0].contains("format"));
	studio.plays({{7, folded}, {8, folded}});
	// A new preset starts at 0 dB in the monitor's own configuration, and plays at once.
	room = run(studio.client, "controlRoom.addDownmixPreset", {{"number", 1}});
	CHECK(room.at("monitors")[0].at("downmixPresets").size() == 2);
	CHECK(room.at("monitors")[0].at("downmixPreset") == 2);
	CHECK(!room.at("monitors")[0].at("downmixPresets")[1].contains("format"));
	CHECK(room.at("monitors")[0].at("downmixPresets")[1].at("sideLevel") == 0.0);
	CHECK(room.at("monitors")[0].at("downmixPresets")[1].at("topLevel") == 0.0);
	studio.plays({{7, folded}, {8, folded}});
	// Each preset keeps its own levels.
	studio.setChannel({{"type", "monitor"}, {"number", 1}, {"downmix", {{"gain", -6.0}}}});
	studio.plays({{7, folded * gain(-6.0)}, {8, folded * gain(-6.0)}});
	room = studio.setChannel({{"type", "monitor"}, {"number", 1}, {"downmixPreset", 1}});
	CHECK(room.at("monitors")[0].at("downmixPreset") == 1);
	CHECK(room.at("monitors")[0].at("downmixPresets")[1].at("gain") == -6.0);
	studio.plays({{7, folded}, {8, folded}});
	// A preset's output configuration is its own too, and a change of the one that plays builds the graph again.
	const uint64_t builds = studio.engine.graphBuilds();
	studio.setChannel({{"type", "monitor"}, {"number", 1}, {"downmix", {{"format", "mono"}}}});
	studio.render();
	CHECK(studio.engine.graphBuilds() == builds + 1);
	CHECK(studio.setChannel({{"type", "monitor"}, {"number", 1}, {"downmixPreset", 1}})
			  .at("monitors")[0]
			  .at("downmixPresets")[0]
			  .at("format") == "mono");
	studio.setChannel({{"type", "monitor"}, {"number", 1}, {"downmixPreset", 2}});
	studio.render();
	CHECK(studio.engine.graphBuilds() == builds + 2);
	studio.plays({{7, folded * gain(-6.0)}, {8, folded * gain(-6.0)}});
	// Removing the second keeps the first, which is selected; it plays its own output configuration, mono.
	room = run(studio.client, "controlRoom.removeDownmixPreset", {{"number", 1}, {"preset", 2}});
	CHECK(room.at("monitors")[0].at("downmixPresets").size() == 1);
	CHECK(room.at("monitors")[0].at("downmixPreset") == 1);
	CHECK(room.at("monitors")[0].at("downmixPresets")[0].at("format") == "mono");
	// A monitor keeps one preset, and only monitors have them.
	CHECK_THAT(reject(studio.client, "controlRoom.removeDownmixPreset", {{"number", 1}, {"preset", 1}}),
		ContainsSubstring("keeps one downmix preset"));
	CHECK_THAT(
		reject(studio.client, "controlRoom.setChannel", {{"type", "monitor"}, {"number", 1}, {"downmixPreset", 2}}),
		ContainsSubstring("no downmix preset 2"));
	CHECK_THAT(reject(studio.client, "controlRoom.addDownmixPreset", {{"number", 2}}),
		ContainsSubstring("no monitor channel 2"));
	CHECK_THAT(reject(studio.client, "controlRoom.removeDownmixPreset", {{"number", 1}, {"preset", 2}}),
		ContainsSubstring("no downmix preset 2"));
	run(studio.client, "controlRoom.addChannel", {{"type", "phones"}});
	CHECK_THAT(reject(studio.client, "controlRoom.setChannel", {{"type", "phones"}, {"downmixPreset", 1}}),
		ContainsSubstring("has no downmix preset"));
	CHECK_THAT(reject(studio.client, "controlRoom.setChannel", {{"type", "phones"}, {"downmix", {{"gain", 1.0}}}}),
		ContainsSubstring("has no downmix"));

	// With three presets, whose readings differ, the number selected stays the one selected: removing the middle one,
	// which plays, leaves that number to the third one, and removing one before the selected one moves it up with it.
	run(studio.client, "controlRoom.addDownmixPreset", {{"number", 1}});
	run(studio.client, "controlRoom.addDownmixPreset", {{"number", 1}});
	studio.setChannel({{"type", "monitor"}, {"number", 1}, {"downmix", {{"gain", -3.0}}}});
	room = studio.setChannel({{"type", "monitor"}, {"number", 1}, {"downmixPreset", 2}});
	CHECK(room.at("monitors")[0].at("downmixPresets").size() == 3);
	CHECK(room.at("monitors")[0].at("downmixPresets")[1].at("gain") == 0.0);
	studio.plays({{7, folded}, {8, folded}});
	room = run(studio.client, "controlRoom.removeDownmixPreset", {{"number", 1}, {"preset", 2}});
	CHECK(room.at("monitors")[0].at("downmixPresets").size() == 2);
	CHECK(room.at("monitors")[0].at("downmixPreset") == 2);
	CHECK(room.at("monitors")[0].at("downmixPresets")[1].at("gain") == -3.0);
	studio.plays({{7, folded * gain(-3.0)}, {8, folded * gain(-3.0)}});
	room = run(studio.client, "controlRoom.removeDownmixPreset", {{"number", 1}, {"preset", 1}});
	CHECK(room.at("monitors")[0].at("downmixPresets").size() == 1);
	CHECK(room.at("monitors")[0].at("downmixPreset") == 1);
	CHECK(room.at("monitors")[0].at("downmixPresets")[0].at("gain") == -3.0);
	studio.plays({{7, folded * gain(-3.0)}, {8, folded * gain(-3.0)}});
}

TEST_CASE("a monitor's downmix preset low-passes the LFE channel of the main mix alone", "[integration]")
{
	SurroundStudio studio("stereo", 2);
	const double mid = std::sqrt(0.5);
	// The LFE channel alone, folded to left and right at -3.01 dB: the filter is off at first.
	studio.set({{"soloLfe", true}});
	studio.plays({{7, mid}, {8, mid}});
	// A second-order Butterworth low-pass at 120 Hz leaves the device's 441 Hz sine at -22.6 dB.
	const double through = 1.0 / std::sqrt(1.0 + std::pow(441.0 / 120.0, 4.0));
	const auto level = [&studio](int output)
	{
		const int64_t from = studio.end - 4800;
		return amplitude(studio.capture(output, from, studio.end), from, 441.0);
	};
	const auto lowPasses = [&](double expected)
	{
		studio.render(960); // the graph built, the monitor glided in and the filter settled
		studio.render(4800);
		CHECK(std::abs((level(7) / expected) - 1.0) < 0.02);
		CHECK(std::abs((level(8) / expected) - 1.0) < 0.02);
	};
	const uint64_t builds = studio.engine.graphBuilds();
	Json room = studio.setChannel({{"type", "monitor"}, {"number", 1}, {"downmix", {{"lfeLowPass", true}}}});
	CHECK(room.at("monitors")[0].at("downmixPresets")[0].at("lfeLowPass") == true);
	// The filter turns the LFE channel down, and the graph is built again: it is no level that glides.
	lowPasses(mid * 0.5 * through);
	CHECK(studio.engine.graphBuilds() > builds);
	// The speakers, and the LFE level of the preset, stay as they are.
	studio.set({{"soloLfe", false}, {"soloLeftRight", true}});
	studio.render(960); // the filtered LFE rings out
	studio.plays({{7, 1.0}, {8, 1.0}});
	room = studio.setChannel({{"type", "monitor"}, {"number", 1}, {"downmix", {{"lfeLevel", -12.0}}}});
	CHECK(room.at("monitors")[0].at("downmixPresets")[0].at("lfeLevel") == -12.0);
	studio.set({{"soloLeftRight", false}, {"soloLfe", true}});
	lowPasses(mid * 0.5 * gain(-12.0) * through);
	// Off again, the LFE channel plays as it is.
	studio.setChannel({{"type", "monitor"}, {"number", 1}, {"downmix", {{"lfeLowPass", false}}}});
	lowPasses(mid * 0.5 * gain(-12.0));
}

TEST_CASE("a monitor's downmix preset encodes the surround channels as Lt/Rt downmixing 5.1 to stereo", "[integration]")
{
	SurroundStudio studio("stereo", 2);
	const double mid = std::sqrt(0.5);
	// The encoding is a matrix (p. 835): each surround channel plays in both outputs, at a and b with opposite signs,
	//   left = L + 0.707 C - a Ls - b Rs, right = R + 0.707 C + b Ls + a Rs,
	// so that a decoder finds it by what lies in both. Its own gains are 1 and b / a, and the preset's surround level,
	// which the encoding sets to -1.2 dB as it switches on, is a.
	const double a = std::sqrt(19.0 / 25.0);
	const double b = std::sqrt(6.0 / 25.0);
	const double level = gain(-1.2);
	CHECK(std::abs(level - a) < 1e-3);
	// The left surround channel alone: both outputs carry it.
	studio.playsInputs({"Ls"});
	Json room = studio.setChannel({{"type", "monitor"}, {"number", 1}, {"downmix", {{"ltRt", true}}}});
	CHECK(room.at("monitors")[0].at("downmixPresets")[0].at("ltRt") == true);
	CHECK(room.at("monitors")[0].at("downmixPresets")[0].at("surroundLevel") == -1.2);
	studio.plays({{7, -level}, {8, level * (b / a)}});
	// The right surround channel alone: the same, the other way around.
	studio.playsInputs({"Rs"});
	studio.plays({{7, -(level * (b / a))}, {8, level}});
	// The front speakers fold as they do without the encoding.
	studio.playsInputs({"L", "R", "C"});
	studio.set({{"soloFront", true}});
	const double front = 1.0 + mid;
	studio.plays({{7, front}, {8, front}});
	// A surround level given with the switch stays the one given.
	room =
		studio.setChannel({{"type", "monitor"}, {"number", 1}, {"downmix", {{"ltRt", false}, {"surroundLevel", 0.0}}}});
	CHECK(room.at("monitors")[0].at("downmixPresets")[0].at("surroundLevel") == 0.0);
	room =
		studio.setChannel({{"type", "monitor"}, {"number", 1}, {"downmix", {{"ltRt", true}, {"surroundLevel", -6.0}}}});
	CHECK(room.at("monitors")[0].at("downmixPresets")[0].at("surroundLevel") == -6.0);
	// Only a 5.1 main mix that the preset downmixes to stereo is encoded: its output configuration that keeps the
	// surround channels folds them as before.
	studio.set({{"soloFront", false}, {"soloSurround", true}});
	studio.playsInputs({"Ls", "Rs"});
	studio.setChannel({{"type", "monitor"}, {"number", 1}, {"downmix", {{"format", "5.1"}}}});
	studio.plays({{7, 0.5 * gain(-6.0)}, {8, 0.5 * gain(-6.0)}});
}

TEST_CASE("a monitor's filters keep their states when the graph is built again during playback", "[integration]")
{
	// A 100 Hz sine, whose period is a whole number of frames, so that a settled window of the monitor lines up with
	// one that comes later.
	SurroundStudio studio("stereo", 2, "5.1", 100.0);
	constexpr int64_t period = 480;
	studio.set({{"soloLfe", true}});
	studio.setChannel({{"type", "monitor"}, {"number", 1}, {"downmix", {{"lfeLowPass", true}}}});
	studio.render(4800); // the monitor glided in and the low-pass settled
	studio.render(period);
	const int64_t beforeStart = studio.end - period - g_block;
	const std::vector<float> before = studio.capture(7, beforeStart, studio.end);
	// A track added during playback builds a graph again: the low-pass goes on where it was, so the monitor plays the
	// sine it played, without a jump (the states start at zero with a new graph, a click).
	const uint64_t builds = studio.engine.graphBuilds();
	run(studio.client, "track.add", {{"type", "audio"}});
	studio.render(2 * g_block); // the block that builds the graph, then one of the new graph
	CHECK(studio.engine.graphBuilds() > builds);
	const int64_t afterStart = studio.end - (2 * g_block);
	const std::vector<float> after = studio.capture(7, afterStart, studio.end);
	REQUIRE(after.size() == static_cast<size_t>(2 * g_block));
	size_t wrong = 0;
	for (int64_t block = 0; block < 2; ++block)
	{
		// The frame of the settled window that the block's first one lines up with, a whole period before it.
		int64_t align = ((afterStart + (block * g_block)) - beforeStart) % period;
		if (align < 0)
			align += period;
		REQUIRE(align + g_block <= static_cast<int64_t>(before.size()));
		for (int64_t i = 0; i < g_block; ++i)
			wrong += std::abs(after[static_cast<size_t>((block * g_block) + i)] -
						 before[static_cast<size_t>(align + i)]) > 1e-6
				? 1
				: 0;
	}
	CHECK(wrong == 0);
	const auto peak =
		*std::max_element(after.begin(), after.end(), [](float x, float y) { return std::abs(x) < std::abs(y); });
	CHECK(std::abs(peak) > 0.2);
}

TEST_CASE("a monitor's downmix preset turns the surround channels by 90 degrees for Lt/Rt encoding", "[integration]")
{
	SurroundStudio studio("stereo", 2, "5.1", 1000.0);
	const auto turnedBy = [&studio](int output)
	{
		const int64_t from = studio.end - 4800;
		return turned(studio.capture(output, from, studio.end), from, 1000.0);
	};
	// Without the phase shift a surround channel reaches the monitor as it is.
	studio.set({{"soloSurround", true}});
	studio.render(4800);
	const double plain = turnedBy(7);
	studio.setChannel({{"type", "monitor"}, {"number", 1}, {"downmix", {{"ltRt", true}, {"ltRtPhaseShift", true}}}});
	studio.render(4800);
	const double surround = turnedBy(7);
	// The front speakers go through the other branch of the network, so that the surrounds stay 90 degrees from them.
	studio.set({{"soloSurround", false}, {"soloFront", true}});
	studio.render(4800);
	const double front = turnedBy(7);
	const double turn = std::abs(std::remainder(surround - front, 360.0));
	CHECK(std::abs(turn - 90.0) < 12.0);
	// Without the Lt/Rt encoding the phase shift does nothing.
	studio.set({{"soloFront", false}, {"soloSurround", true}});
	studio.setChannel({{"type", "monitor"}, {"number", 1}, {"downmix", {{"ltRt", false}}}});
	studio.render(4800);
	const double unencoded = turnedBy(7);
	CHECK(std::abs(std::remainder(unencoded - plain, 360.0)) < 12.0);
}

TEST_CASE("downmix levels and speaker solos glide over a block without building a graph", "[integration]")
{
	SurroundStudio studio("5.1", 6);
	const uint64_t builds = studio.engine.graphBuilds();
	for (int step = 1; step <= 4; ++step)
		studio.setChannel(
			{{"type", "monitor"}, {"number", 1}, {"downmix", {{"centerLevel", -3.0 * step}}}, {"save", false}});
	studio.set({{"soloLeftRight", true}});
	studio.set({{"soloLfe", true}});
	studio.set({{"soloLfe", false}, {"soloLeftRight", false}});
	studio.setChannel({{"type", "monitor"}, {"number", 1}, {"downmix", {{"centerLevel", 0.0}}}, {"save", true}});
	CHECK(studio.engine.graphBuilds() == builds);
	studio.render();
	studio.render();
	const auto atPeak = [&studio]
	{
		for (int guard = 0; guard < 30 && std::abs(Studio::sine(studio.end, studio.end + 1)[0]) <= 0.45; ++guard)
			studio.render();
	};
	// A downmix level step glides from the last block's gain to the new one across the block.
	atPeak();
	studio.setChannel({{"type", "monitor"}, {"number", 1}, {"downmix", {{"gain", -144.0}}}});
	studio.render();
	int64_t start = studio.end - g_block;
	const double wet = Studio::sine(start, start + 1)[0];
	const double downmixWet = studio.capture(7, start, start + 1)[0];
	const double downmixExpected = wet * (1.0 + ((gain(-144.0) - 1.0) / static_cast<double>(g_block)));
	CHECK(std::abs(downmixWet - downmixExpected) < 1e-5);
	CHECK(std::abs(downmixWet) > 0.1);

	// A solo changes the whole matrix, so it fades from the old matrix to the new one over a block.
	studio.setChannel({{"type", "monitor"}, {"number", 1}, {"downmix", {{"gain", 0.0}}}});
	studio.render();
	studio.render();
	atPeak();
	studio.set({{"soloLfe", true}});
	studio.render();
	start = studio.end - g_block;
	const double soloWet = studio.capture(11, start, start + 1)[0];
	const double soloExpected =
		Studio::sine(start, start + 1)[0] * (1.0 + ((0.0 - 1.0) / static_cast<double>(g_block)));
	CHECK(std::abs(soloWet - soloExpected) < 1e-5);
	CHECK(std::abs(soloWet) > 0.1);
}

TEST_CASE("the speaker solos leave out speakers the stereo main mix does not have", "[integration]")
{
	Studio studio;
	const double mix = gain(-6.0);
	REQUIRE(studio.set({{"soloLfe", true}, {"soloSurround", true}}).at("soloLfe") == true);
	studio.plays({{3, mix}});
	studio.set({{"soloLfe", false}, {"soloSurround", false}});
	studio.plays({{3, mix}});
}

TEST_CASE("a monitor's downmix preset survives a restart while the speaker solos last for the session", "[integration]")
{
	const gnubase::test::TempDir dir;
	{
		Engine engine(gnubase::audio::makeBackends(), dir.path());
		Client client(engine);
		const Json fresh = run(client, "controlRoom.get");
		for (const char* field :
			{"soloLeftRight", "soloFront", "soloSurround", "soloLfe", "soloCenter", "soloSurroundFront"})
			CHECK(fresh.at(field) == false);
		run(client, "controlRoom.addChannel", {{"type", "monitor"}});
		run(client, "controlRoom.addChannel", {{"type", "phones"}});
		Json room = run(client, "controlRoom.get");
		CHECK(!room.at("monitors")[0].at("downmixPresets")[0].contains("format"));
		CHECK(room.at("monitors")[0].at("downmixPresets")[0].at("centerLevel") == 0.0);
		CHECK(room.at("monitors")[0].at("downmixPresets")[0].at("lfeLevel") == 0.0);
		CHECK(room.at("monitors")[0].at("downmixPresets")[0].at("surroundLevel") == 0.0);
		CHECK(room.at("monitors")[0].at("downmixPresets")[0].at("gain") == 0.0);
		CHECK(room.at("monitors")[0].at("downmixPresets")[0].at("lfeLowPass") == false);
		CHECK(room.at("monitors")[0].at("downmixPresets")[0].at("ltRt") == false);
		CHECK(room.at("monitors")[0].at("downmixPresets")[0].at("ltRtPhaseShift") == false);
		CHECK_THAT(reject(client, "controlRoom.setChannel", {{"type", "phones"}, {"downmix", {{"gain", -3.0}}}}),
			ContainsSubstring("has no downmix"));
		CHECK_THAT(
			reject(client, "controlRoom.setChannel", {{"type", "monitor"}, {"downmix", {{"centerLevel", 200.0}}}}),
			ContainsSubstring("centerLevel"));
		CHECK_THAT(reject(client, "controlRoom.setChannel", {{"type", "monitor"}, {"downmix", {{"sideshow", 0.0}}}}),
			ContainsSubstring("sideshow"));
		CHECK_THAT(reject(client, "controlRoom.setChannel", {{"type", "monitor"}, {"downmix", {{"ltRt", 1}}}}),
			ContainsSubstring("ltRt"));
		CHECK_THAT(
			reject(client, "controlRoom.setChannel", {{"type", "monitor"}, {"downmix", {{"lfeLowPass", "yes"}}}}),
			ContainsSubstring("lfeLowPass"));

		// A setting saved before the solos and downmix presets existed gets their defaults.
		run(client, "settings.set",
			{{"key", "audio.controlRoom"},
				{"value", {{"enabled", true}, {"monitors", {{{"name", "Old"}, {"format", "stereo"}}}}}}});
		const Json old = run(client, "controlRoom.get");
		CHECK(old.at("enabled") == true);
		CHECK(old.at("soloLeftRight") == false);
		CHECK(!old.at("monitors")[0].at("downmixPresets")[0].contains("format"));
		CHECK(old.at("monitors")[0].at("downmixPresets")[0].at("gain") == 0.0);

		// A setting from before a monitor kept downmix presets has its downmix as the first one.
		run(client, "settings.set",
			{{"key", "audio.controlRoom"},
				{"value",
					{{"monitors",
						{{{"name", "Older"}, {"format", "stereo"},
							{"downmix", {{"centerLevel", -2.0}, {"surroundLevel", -7.0}, {"gain", -5.0}}}}}}}}});
		const Json older = run(client, "controlRoom.get");
		CHECK(older.at("monitors")[0].at("downmixPreset") == 1);
		CHECK(older.at("monitors")[0].at("downmixPresets").size() == 1);
		CHECK(older.at("monitors")[0].at("downmixPresets")[0].at("centerLevel") == -2.0);
		CHECK(older.at("monitors")[0].at("downmixPresets")[0].at("gain") == -5.0);
		// Its surroundLevel reached the side and top channels too, which had levels of their own only later.
		CHECK(older.at("monitors")[0].at("downmixPresets")[0].at("surroundLevel") == -7.0);
		CHECK(older.at("monitors")[0].at("downmixPresets")[0].at("sideLevel") == -7.0);
		CHECK(older.at("monitors")[0].at("downmixPresets")[0].at("topLevel") == -7.0);
		CHECK(!older.at("monitors")[0].contains("downmix"));

		run(client, "controlRoom.set", {{"soloSurround", true}, {"soloCenter", true}});
		run(client, "controlRoom.setChannel",
			{{"type", "monitor"},
				{"downmix",
					{{"format", "mono"}, {"centerLevel", -4.5}, {"lfeLevel", -6.0}, {"surroundLevel", -9.0},
						{"gain", -1.0}}}});
		// A second preset, selected, with a level of its own.
		run(client, "controlRoom.addDownmixPreset", {{"number", 1}});
		run(client, "controlRoom.setChannel",
			{{"type", "monitor"}, {"number", 1},
				{"downmix",
					{{"format", "LRC"}, {"topLevel", -3.0}, {"lfeLowPass", true}, {"ltRt", true},
						{"ltRtPhaseShift", true}}}});
	}
	Engine engine(gnubase::audio::makeBackends(), dir.path());
	Client client(engine);
	const Json room = run(client, "controlRoom.get");
	for (const char* field :
		{"soloLeftRight", "soloFront", "soloSurround", "soloLfe", "soloCenter", "soloSurroundFront"})
		CHECK(room.at(field) == false);
	const Json stored = run(client, "settings.get", {{"key", "audio.controlRoom"}}).at("value");
	CHECK(!stored.contains("soloSurround"));
	CHECK(!stored.contains("soloCenter"));
	CHECK(room.at("monitors")[0].at("downmixPresets")[0].at("format") == "mono");
	CHECK(room.at("monitors")[0].at("downmixPresets")[0].at("centerLevel") == -4.5);
	CHECK(room.at("monitors")[0].at("downmixPresets")[0].at("lfeLevel") == -6.0);
	CHECK(room.at("monitors")[0].at("downmixPresets")[0].at("surroundLevel") == -9.0);
	CHECK(room.at("monitors")[0].at("downmixPresets")[0].at("gain") == -1.0);
	CHECK(room.at("monitors")[0].at("downmixPresets").size() == 2);
	CHECK(room.at("monitors")[0].at("downmixPreset") == 2);
	CHECK(room.at("monitors")[0].at("downmixPresets")[1].at("format") == "LRC");
	CHECK(room.at("monitors")[0].at("downmixPresets")[1].at("topLevel") == -3.0);
	CHECK(room.at("monitors")[0].at("downmixPresets")[1].at("lfeLowPass") == true);
	CHECK(room.at("monitors")[0].at("downmixPresets")[1].at("ltRt") == true);
	CHECK(room.at("monitors")[0].at("downmixPresets")[1].at("ltRtPhaseShift") == true);
	CHECK(room.at("monitors")[0].at("downmixPresets")[0].at("ltRt") == false);
}

TEST_CASE("Exclusive Device Ports for Monitor Channels keeps monitors from sharing their ports", "[integration]")
{
	const gnubase::test::TempDir dir;
	Engine engine(gnubase::audio::makeBackends(), dir.path());
	Client client(engine);
	run(client, "audio.setDevice", {{"outputChannels", 4}});
	run(client, "controlRoom.addChannel", {{"type", "monitor"}, {"ports", {"Output 1", "Output 2"}}});
	run(client, "controlRoom.addChannel", {{"type", "monitor"}, {"ports", {"Output 1", "Output 3"}}});
	Json room = run(client, "controlRoom.get");
	CHECK(room.at("monitors")[0].at("ports") == Json{"Output 1", "Output 2"});
	CHECK(room.at("monitors")[1].at("ports") == Json{"Output 1", "Output 3"});

	run(client, "settings.set", {{"key", "audio.controlRoomExclusiveMonitorPorts"}, {"value", true}});
	room = run(
		client, "controlRoom.setChannel", {{"type", "monitor"}, {"number", 2}, {"ports", {"Output 2", "Output 3"}}});
	CHECK(room.at("monitors")[0].at("ports") == Json{"Output 1", ""});
	CHECK(room.at("monitors")[1].at("ports") == Json{"Output 2", "Output 3"});

	// Off again, monitors share their ports as before.
	run(client, "settings.set", {{"key", "audio.controlRoomExclusiveMonitorPorts"}, {"value", false}});
	run(client, "controlRoom.setChannel", {{"type", "monitor"}, {"number", 1}, {"ports", {"Output 1", "Output 2"}}});
	room = run(
		client, "controlRoom.setChannel", {{"type", "monitor"}, {"number", 2}, {"ports", {"Output 1", "Output 3"}}});
	CHECK(room.at("monitors")[0].at("ports") == Json{"Output 1", "Output 2"});
	CHECK(room.at("monitors")[1].at("ports") == Json{"Output 1", "Output 3"});
}

TEST_CASE("auditions and previews play on the phones channel when Use Phones Channel as Preview Channel is on",
	"[integration]")
{
	const gnubase::test::TempDir dir;
	Engine engine(gnubase::audio::makeBackends(), dir.path());
	Client client(engine);
	run(client, "audio.setDevice",
		{{"blockSize", g_block}, {"inputChannels", 0}, {"outputChannels", 8}, {"captureSeconds", 1.0}});
	gnubase::test::Audio audio;
	audio.channels = 2;
	audio.sampleRate = 48000;
	audio.samples.assign(static_cast<size_t>(2000) * 2, 0.25F);
	const std::filesystem::path file = dir.path() / "preview.wav";
	gnubase::test::writeWav(file, audio);
	const ObjectId track = run(client, "track.add", {{"type", "audio"}, {"timeBase", "linear"}, {"channels", 2}})
							   .at("track")
							   .at("id")
							   .get<ObjectId>();
	const ObjectId media = run(client, "media.add", {{"path", file.u8string()}}).at("media").at("id").get<ObjectId>();
	const ObjectId clip = run(client, "clip.add", {{"media", media}}).at("clip").at("id").get<ObjectId>();
	run(client, "audioEvent.add",
		{{"track", track}, {"clip", clip}, {"position", 0}, {"offset", 0}, {"length", 2000}, {"volume", 0.0}});
	run(client, "controlRoom.addChannel", {{"type", "monitor"}, {"ports", {"Output 3", "Output 4"}}});
	run(client, "controlRoom.addChannel", {{"type", "phones"}, {"ports", {"Output 5", "Output 6"}}});
	run(client, "controlRoom.set", {{"enabled", true}});

	int64_t end = 0;
	const auto render = [&]
	{
		run(client, "audio.render", {{"frames", g_block}});
		end += g_block;
	};
	const auto plays = [&](int output, float expected)
	{
		const std::vector<float> samples =
			run(client, "audio.capture", {{"channel", output - 1}, {"start", end - g_block}, {"frames", g_block}})
				.at("samples")
				.get<std::vector<float>>();
		for (const float sample : samples)
			CHECK(sample == expected);
	};
	render();
	render(); // settle the control room
	run(client, "audition.start", {{"track", track}, {"position", 0}});
	render();
	render();
	plays(3, 0.25F);
	plays(4, 0.25F);
	plays(5, 0.0F);
	plays(6, 0.0F);
	run(client, "audition.stop");
	render();
	render();

	// Use Phones Channel as Preview Channel: the phones play the audition instead of the monitors.
	run(client, "settings.set", {{"key", "audio.controlRoomPhonesPreview"}, {"value", true}});
	render();
	render();
	run(client, "audition.start", {{"track", track}, {"position", 0}});
	render();
	render();
	plays(1, 0.0F);
	plays(2, 0.0F);
	plays(3, 0.0F);
	plays(4, 0.0F);
	plays(5, 0.25F);
	plays(6, 0.25F);
	run(client, "audition.stop");
}

TEST_CASE("the control room keeps its channels as presets of its own and applies them", "[integration]")
{
	const gnubase::test::TempDir dir;
	{
		Engine engine(gnubase::audio::makeBackends(), dir.path());
		Client client(engine);
		run(client, "audio.setDevice", {{"inputChannels", 3}, {"outputChannels", 6}});
		CHECK(run(client, "controlRoom.presets").at("presets").empty());
		CHECK_THAT(reject(client, "controlRoom.applyPreset", {{"name", "Studio A"}}),
			ContainsSubstring("no control room preset Studio A"));

		// A studio: a stereo monitor on its own ports, the phones, an external input and the talkback.
		run(client, "controlRoom.addChannel", {{"type", "monitor"}, {"ports", {"Output 3", "Output 4"}}});
		run(client, "controlRoom.setChannel", {{"type", "monitor"}, {"number", 1}, {"gain", 3.0}, {"phase", true}});
		run(client, "controlRoom.setChannel",
			{{"type", "monitor"}, {"number", 1}, {"downmix", {{"centerLevel", -3.0}}}});
		run(client, "controlRoom.addChannel", {{"type", "phones"}, {"ports", {"Output 5", "Output 6"}}});
		run(client, "controlRoom.addChannel",
			{{"type", "external"}, {"name", "Tape"}, {"ports", {"Input 1", "Input 2"}}});
		run(client, "controlRoom.addChannel", {{"type", "talkback"}, {"ports", {"Input 3"}}});
		run(client, "controlRoom.set", {{"enabled", true}});
		REQUIRE(gnubase::test::waitForEvent(
			client, "controlRoom.changed", [](const Json& event) { return event.at("enabled") == true; }));
		CHECK_THAT(reject(client, "controlRoom.savePreset", {{"name", ""}}), ContainsSubstring("must not be empty"));
		run(client, "controlRoom.savePreset", {{"name", "Studio A"}});

		// The preset keeps what the Control Room page sets up, not what each channel plays (pp. 523-528).
		Json presets = run(client, "controlRoom.presets").at("presets");
		REQUIRE(presets.size() == 1);
		CHECK(presets[0].at("name") == "Studio A");
		CHECK(presets[0].at("exclusiveMonitorPorts") == false);
		REQUIRE(presets[0].at("monitors").size() == 1);
		CHECK(presets[0].at("monitors")[0].at("format") == "stereo");
		CHECK(presets[0].at("monitors")[0].at("ports") == Json{"Output 3", "Output 4"});
		CHECK(presets[0].at("monitors")[0].at("gain") == 3.0);
		CHECK(presets[0].at("monitors")[0].at("phase") == true);
		CHECK(presets[0].at("monitors")[0].at("downmixPresets")[0].at("centerLevel") == -3.0);
		CHECK(!presets[0].at("monitors")[0].contains("level"));
		CHECK(!presets[0].at("monitors")[0].contains("source"));
		CHECK(presets[0].at("phones")[0].at("ports") == Json{"Output 5", "Output 6"});
		CHECK(presets[0].at("externals")[0].at("name") == "Tape");
		CHECK(presets[0].at("externals")[0].at("ports") == Json{"Input 1", "Input 2"});
		CHECK(presets[0].at("talkbacks")[0].at("ports") == Json{"Input 3"});
		CHECK(run(client, "settings.get", {{"key", "audio.controlRoomPresets"}}).at("value").contains("Studio A"));

		// Another studio: a second monitor, an external input that is gone and the monitor elsewhere.
		run(client, "controlRoom.addChannel", {{"type", "monitor"}, {"ports", {"Output 1", "Output 2"}}});
		run(client, "controlRoom.removeChannel", {{"type", "external"}, {"number", 1}});
		run(client, "controlRoom.setChannel",
			{{"type", "monitor"}, {"number", 1}, {"ports", {"Output 5", "Output 6"}}, {"gain", 0.0}, {"phase", false}});
		run(client, "controlRoom.setChannel", {{"type", "phones"}, {"name", "Headphones"}});
		run(client, "settings.set", {{"key", "audio.controlRoomExclusiveMonitorPorts"}, {"value", true}});
		run(client, "controlRoom.set", {{"level", -10.0}, {"source", "cue1"}});
		run(client, "controlRoom.savePreset", {{"name", "Studio B"}});
		CHECK(run(client, "controlRoom.presets").at("presets").size() == 2);

		// The phones are listening at -30 dB, off, on cue1: applying a preset leaves that alone, as it leaves the
		// control room channel's level and source (p. 521).
		run(client, "controlRoom.setChannel",
			{{"type", "phones"}, {"number", 1}, {"on", false}, {"level", -30.0}, {"source", "cue1"}});

		// Applying one brings back its channels, and the ports that it had them on.
		const Json applied = run(client, "controlRoom.applyPreset", {{"name", "Studio A"}});
		CHECK(gnubase::test::waitForEvent(client, "controlRoom.changed",
			[](const Json& event)
			{
				const Json& monitors = event.at("monitors");
				return monitors.size() == 1 && monitors[0].at("ports") == Json{"Output 3", "Output 4"};
			}));
		CHECK(applied.at("monitors").size() == 1);
		CHECK(applied.at("monitors")[0].at("gain") == 3.0);
		CHECK(applied.at("monitors")[0].at("phase") == true);
		CHECK(applied.at("monitors")[0].at("ports") == Json{"Output 3", "Output 4"});
		CHECK(applied.at("monitors")[0].at("downmixPresets")[0].at("centerLevel") == -3.0);
		CHECK(applied.at("phones")[0].at("name") == "Phones");
		CHECK(applied.at("externals").size() == 1);
		CHECK(applied.at("externals")[0].at("ports") == Json{"Input 1", "Input 2"});
		CHECK(applied.at("monitor") == 1);
		// What the channels play is the user's, not the preset's.
		CHECK(applied.at("level") == -10.0);
		CHECK(applied.at("source") == "cue1");
		CHECK(applied.at("phones")[0].at("on") == false);
		CHECK(applied.at("phones")[0].at("level") == -30.0);
		CHECK(applied.at("phones")[0].at("source") == "cue1");
		CHECK(applied.at("enabled") == true);
		CHECK(run(client, "settings.get", {{"key", "audio.controlRoomExclusiveMonitorPorts"}}).at("value") == false);
		CHECK(run(client, "audio.ports").at("outputs")[2].at("controlRoom") == Json{"Monitor 1"});

		// Saving one of the same name replaces it; removing one it doesn't have is refused.
		run(client, "controlRoom.savePreset", {{"name", "Studio B"}});
		CHECK(run(client, "controlRoom.presets").at("presets").size() == 2);
		CHECK_THAT(reject(client, "controlRoom.removePreset", {{"name", "Studio C"}}),
			ContainsSubstring("no control room preset Studio C"));
		run(client, "controlRoom.removePreset", {{"name", "Studio B"}});
		presets = run(client, "controlRoom.presets").at("presets");
		REQUIRE(presets.size() == 1);
		CHECK(presets[0].at("name") == "Studio A");
	}
	// The presets belong to the user: they come back with the next start.
	Engine engine(gnubase::audio::makeBackends(), dir.path());
	Client client(engine);
	const Json presets = run(client, "controlRoom.presets").at("presets");
	REQUIRE(presets.size() == 1);
	CHECK(presets[0].at("name") == "Studio A");
	CHECK(presets[0].at("monitors")[0].at("ports") == Json{"Output 3", "Output 4"});
	CHECK(run(client, "controlRoom.get").at("monitors").size() == 1);
	run(client, "controlRoom.removeChannel", {{"type", "monitor"}, {"number", 1}});
	CHECK(run(client, "controlRoom.get").at("monitors").empty());
	const Json applied = run(client, "controlRoom.applyPreset", {{"name", "Studio A"}});
	CHECK(applied.at("monitors").size() == 1);
	CHECK(applied.at("monitors")[0].at("ports") == Json{"Output 3", "Output 4"});
	CHECK(applied.at("monitors")[0].at("format") == "stereo");
}
