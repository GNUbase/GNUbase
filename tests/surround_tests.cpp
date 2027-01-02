// SPDX-License-Identifier: GPL-3.0-or-later
// 3D and Ambisonics formats and the surround panner (#188, #190, docs/features/surround.md).
#include "engine/audio/hrtf.h"
#include "engine/audiofile/audiofile.h"
#include "engine/document/channelformat.h"
#include "engine/document/stripparameters.h"
#include "engine/document/surroundpan.h"
#include "engine/engine.h"
#include "testutils/heldjob.h"
#include "testutils/testutils.h"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <memory>
#include <numeric>
#include <string>
#include <thread>
#include <utility>
#include <vector>

using namespace gnubase::engine;
using Catch::Approx;
using Catch::Matchers::ContainsSubstring;

namespace
{
	const double g_minus3 = std::sqrt(0.5);
	const double g_pi = 3.14159265358979323846;

	constexpr ChannelFormat g_speakerFormats[] = {ChannelFormat::Lrc, ChannelFormat::Lrs, ChannelFormat::LrcLfe,
		ChannelFormat::LrsLfe, ChannelFormat::Lrcs, ChannelFormat::LrcsLfe, ChannelFormat::Quadro,
		ChannelFormat::QuadroLfe, ChannelFormat::Surround50, ChannelFormat::Surround51, ChannelFormat::Cine60,
		ChannelFormat::Music60, ChannelFormat::Surround70, ChannelFormat::Surround71, ChannelFormat::Surround502,
		ChannelFormat::Surround512, ChannelFormat::Surround504, ChannelFormat::Surround514, ChannelFormat::Surround702,
		ChannelFormat::Surround712, ChannelFormat::Surround704, ChannelFormat::Surround714};

	// The gains of one source channel by the destination's speakers, those that are silent left out.
	std::map<std::string, double> panned(
		ChannelFormat format, double pan, const SurroundPan& settings, int channels = 1, size_t source = 0)
	{
		SurroundGains gains{};
		surroundGains(format, channels, pan, settings, gains);
		std::map<std::string, double> result;
		const std::vector<Speaker>& layout = speakers(format);
		for (size_t c = 0; c < layout.size(); ++c)
			if (std::abs(gains[source][c]) > 1e-6)
				result[speakerName(layout[c])] = gains[source][c];
		return result;
	}

	// The same, with the panner window's speaker states (reference manual p. 829) on.
	std::map<std::string, double> pannedWithSpeakers(
		ChannelFormat format, double pan, const SurroundPan& settings, const SpeakerStates& states, int channels = 1)
	{
		SurroundGains gains{};
		surroundGains(format, channels, pan, settings, gains, states);
		std::map<std::string, double> result;
		const std::vector<Speaker>& layout = speakers(format);
		for (size_t c = 0; c < layout.size(); ++c)
			if (std::abs(gains[0][c]) > 1e-6)
				result[speakerName(layout[c])] = gains[0][c];
		return result;
	}

	void check(const std::map<std::string, double>& actual, const std::map<std::string, double>& expected)
	{
		REQUIRE(actual.size() == expected.size());
		for (const auto& [speaker, gain] : expected)
		{
			INFO(speaker);
			REQUIRE(actual.count(speaker) == 1);
			CHECK(actual.at(speaker) == Approx(gain).margin(1e-6));
		}
	}

	double power(const std::map<std::string, double>& gains)
	{
		double sum = 0.0;
		for (const auto& [speaker, gain] : gains)
			if (speaker != "LFE")
				sum += gain * gain;
		return sum;
	}

	// What a mono source in a direction of the room plays on a destination after Ambisonics of an order.
	std::vector<double> decoded(ChannelFormat ambisonics, ChannelFormat to, double pan, const SurroundPan& settings)
	{
		SurroundGains encoded{};
		surroundGains(ambisonics, 1, pan, settings, encoded);
		const std::vector<float> decoder = conversionGains(ambisonics, to, g_minus3);
		const auto components = static_cast<size_t>(channelCount(ambisonics));
		std::vector<double> result(static_cast<size_t>(channelCount(to)), 0.0);
		for (size_t i = 0; i < decoder.size(); ++i)
			result[i / components] += static_cast<double>(decoder[i]) * encoded[0][i % components];
		return result;
	}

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

	// A track that passes a sine from the device's input to an output bus of a format on the device's outputs from the
	// third on, after the stereo output's.
	class Room
	{
	public:
		explicit Room(const std::string& busFormat, const std::string& trackFormat = "mono", double frequency = 441.0)
		{
			run(client, "audio.setDevice",
				{{"blockSize", 64}, {"inputChannels", 2}, {"outputChannels", 18}, {"captureSeconds", 1},
					{"input", {{"processor", "sine"}, {"parameters", {{"Frequency", frequency}, {"Level", 0.5}}}}}});
			const Json track = run(client, "track.add", {{"type", "audio"}, {"format", trackFormat}});
			trackId = track.at("track").at("id").get<ObjectId>();
			channel = track.at("channel").at("id").get<ObjectId>();
			bus = run(client, "bus.add", {{"direction", "output"}, {"name", "Room"}, {"format", busFormat}})
					  .at("bus")
					  .at("id")
					  .get<ObjectId>();
			const Json input = run(client, "bus.add",
				{{"direction", "input"}, {"name", "In"}, {"format", trackFormat},
					{"ports", trackFormat == "mono" ? Json{"Input 1"} : Json{"Input 1", "Input 2"}}});
			in = input.at("bus").at("id").get<ObjectId>();
			set({{"input", in}, {"output", bus}, {"monitor", true}});
		}

		Json set(Json parameters)
		{
			parameters["channel"] = channel;
			return run(client, "channel.set", parameters).at("channel");
		}

		std::vector<float> output(int index, int64_t start, int64_t frames)
		{
			return run(client, "audio.capture", {{"channel", index}, {"start", start}, {"frames", frames}})
				.at("samples")
				.get<std::vector<float>>();
		}

		// The level of each of the bus's channels over frames, relative to the input's.
		std::vector<double> levels(int channels, int64_t start, int64_t frames)
		{
			const double full = 0.5 / std::sqrt(2.0);
			std::vector<double> result;
			for (int c = 0; c < channels; ++c)
			{
				double sum = 0.0;
				for (const float sample : output(2 + c, start, frames))
					sum += static_cast<double>(sample) * sample;
				result.push_back(std::sqrt(sum / static_cast<double>(frames)) / full);
			}
			return result;
		}

		Engine engine;
		Client client{engine};
		ObjectId trackId = 0;
		ObjectId channel = 0;
		ObjectId bus = 0;
		ObjectId in = 0; // the input bus whose signal the room's track plays
	};

	// Frames of 20 periods of the sine, near enough at 48 kHz.
	constexpr int64_t g_frames = 2177;

	void checkLevels(const std::vector<double>& actual, const std::vector<double>& expected)
	{
		REQUIRE(actual.size() == expected.size());
		for (size_t c = 0; c < actual.size(); ++c)
		{
			INFO("channel " << c);
			CHECK(actual[c] == Approx(expected[c]).margin(2e-3));
		}
	}

	// A group channel in an Ambisonics format that takes the room's track and plays into its output bus.
	ObjectId decodedGroup(Room& room, const std::string& format = "1OA")
	{
		const Json group = run(room.client, "track.add", {{"type", "group"}, {"format", format}}).at("channel");
		const ObjectId id = group.at("id").get<ObjectId>();
		run(room.client, "channel.set", {{"channel", id}, {"output", room.bus}});
		room.set({{"output", id}});
		return id;
	}

	void setDecoder(Room& room, ObjectId group, Json settings)
	{
		run(room.client, "channel.set", {{"channel", group}, {"surround", std::move(settings)}});
	}

	// A 4OA audio track that plays the same sine on all 25 components from a file into an output bus of the same
	// format, which exports it interleaved.
	class FourOrderRoom
	{
	public:
		FourOrderRoom()
		{
			run(client, "audio.setDevice",
				{{"blockSize", 64}, {"inputChannels", 0}, {"outputChannels", 27}, {"captureSeconds", 1}});
			gnubase::test::Audio audio;
			audio.channels = 25;
			audio.sampleRate = 48000;
			for (int frame = 0; frame < 6000; ++frame)
			{
				const auto value =
					static_cast<float>(0.5 * std::sin(2.0 * g_pi * 441.0 * static_cast<double>(frame) / 48000.0));
				for (int c = 0; c < 25; ++c)
					audio.samples.push_back(value);
			}
			const std::filesystem::path media = dir.path() / "ambisonics.wav";
			gnubase::test::writeWav(media, audio);
			const Json added = run(client, "media.add", {{"path", media.u8string()}});
			const ObjectId clip =
				run(client, "clip.add", {{"media", added.at("media").at("id")}}).at("clip").at("id").get<ObjectId>();
			bus = run(client, "bus.add", {{"direction", "output"}, {"name", "Amb"}, {"format", "4OA"}})
					  .at("bus")
					  .at("id")
					  .get<ObjectId>();
			const Json track = run(client, "track.add", {{"type", "audio"}, {"timeBase", "linear"}, {"format", "4OA"}});
			trackId = track.at("track").at("id").get<ObjectId>();
			channel = track.at("channel").at("id").get<ObjectId>();
			run(client, "channel.set", {{"channel", channel}, {"output", bus}});
			run(client, "audioEvent.add",
				{{"track", trackId}, {"clip", clip}, {"position", 0}, {"offset", 0}, {"length", 6000}});
		}

		// Exports the bus from 0 for frames frames; rows[c] is component c.
		std::vector<std::vector<float>> exportBus(ObjectId targetBus, int64_t frames, const char* name)
		{
			const Json job = run(client, "mixdown.export",
				{{"folder", folder.path().u8string()}, {"name", name}, {"channels", {targetBus}},
					{"channelMode", "interleaved"}, {"start", 0}, {"end", frames}, {"sampleFormat", "float32"}})
								 .at("job");
			const Json done = gnubase::test::waitForJob(client, job.at("id").get<uint64_t>());
			INFO(done.dump());
			REQUIRE(done.at("state") == "done");
			lastFile = done.at("result").at("files").at(0).at("path").get<std::string>();
			const std::unique_ptr<AudioFileReader> reader = AudioFileReader::open(lastFile);
			const AudioFileInfo info = reader->info();
			REQUIRE(info.channels == 25);
			std::vector<float> samples(static_cast<size_t>(frames) * 25);
			REQUIRE(reader->read(samples.data(), static_cast<size_t>(frames)) == static_cast<size_t>(frames));
			std::vector<std::vector<float>> rows(25, std::vector<float>(static_cast<size_t>(frames)));
			for (size_t frame = 0; frame < static_cast<size_t>(frames); ++frame)
				for (size_t c = 0; c < 25; ++c)
					rows[c][frame] = samples[(frame * 25) + c];
			return rows;
		}

		std::vector<std::vector<float>> exportBus(int64_t frames, const char* name)
		{
			return exportBus(bus, frames, name);
		}

		Engine engine;
		Client client{engine};
		gnubase::test::TempDir dir;
		gnubase::test::TempDir folder;
		std::string lastFile;
		ObjectId trackId = 0;
		ObjectId channel = 0;
		ObjectId bus = 0;
	};

	// Whether every row has the same samples as the first.
	void checkComponentsAlike(const std::vector<std::vector<float>>& rows, float tolerance = 1e-5f)
	{
		REQUIRE(rows.size() == 25);
		for (size_t c = 1; c < rows.size(); ++c)
		{
			INFO("component " << c);
			REQUIRE(rows[c].size() == rows[0].size());
			float largest = 0.0f;
			for (size_t i = 0; i < rows[0].size(); ++i)
				largest = std::max(largest, std::abs(rows[c][i] - rows[0][i]));
			CHECK(largest < tolerance);
		}
	}

	double rms(const std::vector<float>& samples, size_t from, size_t to)
	{
		double sum = 0.0;
		for (size_t i = from; i < to; ++i)
			sum += static_cast<double>(samples[i]) * samples[i];
		return std::sqrt(sum / static_cast<double>(to - from));
	}
}

TEST_CASE("3D formats fold their top channels into those below", "[unit]")
{
	const auto gain = [](ChannelFormat from, ChannelFormat to, Speaker source, Speaker target)
	{
		const std::vector<float> gains = conversionGains(from, to, g_minus3);
		const auto index = [](ChannelFormat format, Speaker speaker)
		{
			const std::vector<Speaker>& layout = speakers(format);
			return static_cast<size_t>(std::find(layout.begin(), layout.end(), speaker) - layout.begin());
		};
		return gains.at((index(to, target) * speakers(from).size()) + index(from, source));
	};
	// The reference's rule (p. 836): the top channels go to the side channels at -1.5 dB.
	const double minus1Point5 = std::pow(10.0, -1.5 / 20.0);
	const auto wide = ChannelFormat::Surround712;
	CHECK(gain(wide, ChannelFormat::Surround71, Speaker::Tsl, Speaker::Sl) == Approx(minus1Point5));
	CHECK(gain(wide, ChannelFormat::Surround71, Speaker::Tsr, Speaker::Sr) == Approx(minus1Point5));
	CHECK(gain(wide, ChannelFormat::Surround71, Speaker::Tsl, Speaker::L) == 0.0f);
	// And from there as 7.1 goes to 5.1.
	CHECK(gain(wide, ChannelFormat::Surround51, Speaker::Tsl, Speaker::L) == Approx(minus1Point5 * g_minus3));
	CHECK(gain(wide, ChannelFormat::Surround51, Speaker::Tsl, Speaker::Ls) == Approx(minus1Point5 * g_minus3));
	// Four top channels meet two at the sides and the other way around.
	CHECK(gain(ChannelFormat::Surround714, wide, Speaker::Tfl, Speaker::Tsl) == Approx(g_minus3));
	CHECK(gain(ChannelFormat::Surround714, wide, Speaker::Tbl, Speaker::Tsl) == Approx(g_minus3));
	CHECK(gain(wide, ChannelFormat::Surround714, Speaker::Tsr, Speaker::Tbr) == Approx(g_minus3));
}

TEST_CASE("a source on a speaker plays there alone; between speakers it keeps its power", "[unit]")
{
	SurroundPan settings;
	check(panned(ChannelFormat::Surround51, 0.0, settings), {{"C", 1.0}});
	check(panned(ChannelFormat::Surround51, -1.0, settings), {{"L", 1.0}});
	check(panned(ChannelFormat::Surround51, 0.5, settings), {{"C", g_minus3}, {"R", g_minus3}});
	settings.front = -1.0;
	check(panned(ChannelFormat::Surround51, 1.0, settings), {{"Rs", 1.0}});
	check(panned(ChannelFormat::Lrcs, 1.0, settings), {{"Cs", 1.0}});
	settings.front = 0.0;
	check(panned(ChannelFormat::Surround51, -1.0, settings), {{"L", g_minus3}, {"Ls", g_minus3}});
	check(panned(ChannelFormat::Surround71, -1.0, settings), {{"Sl", 1.0}});
	// The top: all the way up, the bottom speakers are silent; a layout without a top ignores it.
	settings.height = 1.0;
	check(panned(ChannelFormat::Surround712, -1.0, settings), {{"Tsl", 1.0}});
	check(panned(ChannelFormat::Surround714, -1.0, settings), {{"Tfl", g_minus3}, {"Tbl", g_minus3}});
	check(panned(ChannelFormat::Surround71, -1.0, settings), {{"Sl", 1.0}});

	for (const ChannelFormat format : g_speakerFormats)
		for (int step = 0; step < 200; ++step)
		{
			// Positions and settings all over their ranges, also outside of the room.
			const auto at = [step](int prime) { return static_cast<double>((step * prime) % 101) / 100.0; };
			settings = {(at(13) * 2.0) - 1.0, (at(29) * 2.0) - 1.0, at(31) * 100.0, (at(37) * 360.0) - 180.0,
				at(41) * 100.0, at(43) * 100.0, at(47) * 100.0, at(53) * 100.0, at(59) * 100.0, 0.0, 0.0};
			INFO(formatName(format) << " step " << step);
			for (const size_t source : {size_t{0}, size_t{1}})
				CHECK(power(panned(format, (at(17) * 2.0) - 1.0, settings, 2, source)) == Approx(1.0).margin(1e-5));
		}
}

TEST_CASE("a stereo source's width and rotation place its sides around its position", "[unit]")
{
	SurroundPan settings;
	check(panned(ChannelFormat::Surround51, 0.0, settings, 2, 0), {{"L", 1.0}});
	check(panned(ChannelFormat::Surround51, 0.0, settings, 2, 1), {{"R", 1.0}});
	settings.width = 0.0;
	check(panned(ChannelFormat::Surround51, 0.0, settings, 2, 0), {{"C", 1.0}});
	// In the middle of the room, a quarter turn clockwise brings the left side to the front.
	settings = {};
	settings.front = 0.0;
	settings.rotation = 90.0;
	check(panned(ChannelFormat::Surround71, 0.0, settings, 2, 0), {{"C", 1.0}});
	check(panned(ChannelFormat::Surround71, 0.0, settings, 2, 1), {{"Ls", g_minus3}, {"Rs", g_minus3}});
}

TEST_CASE("center distribution, divergence and the LFE level spread a source", "[unit]")
{
	SurroundPan settings;
	settings.centerDistribution = 100.0;
	check(panned(ChannelFormat::Surround51, 0.0, settings), {{"L", g_minus3}, {"R", g_minus3}});
	const double third = std::sqrt(1.0 / 3.0);
	settings.frontDivergence = 100.0; // then the center distribution has no effect (p. 827)
	check(panned(ChannelFormat::Surround51, -1.0, settings), {{"L", third}, {"R", third}, {"C", third}});
	settings = {};
	settings.sideDivergence = 100.0;
	check(panned(ChannelFormat::Surround51, -1.0, settings), {{"L", g_minus3}, {"Ls", g_minus3}});
	settings = {};
	settings.heightDivergence = 100.0;
	check(panned(ChannelFormat::Surround714, -1.0, settings), {{"L", g_minus3}, {"Tfl", g_minus3}});
	settings = {};
	settings.lfe = 50.0;
	check(panned(ChannelFormat::Surround51, 0.0, settings), {{"C", 1.0}, {"LFE", 0.5}});
	check(panned(ChannelFormat::Surround51, 0.0, settings, 2, 0), {{"L", 1.0}, {"LFE", 0.5 * g_minus3}});
	check(panned(ChannelFormat::Surround50, 0.0, settings), {{"C", 1.0}});
}

TEST_CASE("the panner window's soloed, muted and disabled speakers shape the gains (p. 829)", "[unit]")
{
	const SurroundPan center; // the source at C
	SurroundPan atRear;
	atRear.front = -1.0;

	SpeakerStates states;
	CHECK(speakerFromName("ACN24") == Speaker::Acn24);
	states.at(Speaker::Acn24) = SpeakerStates::Mute;
	CHECK(states.at(Speaker::Acn24) == SpeakerStates::Mute);
	states = {};
	check(pannedWithSpeakers(ChannelFormat::Surround51, 0.0, center, states), {{"C", 1.0}});

	// Muted: the speaker goes silent, its power is not distributed.
	states.at(Speaker::C) = SpeakerStates::Mute;
	check(pannedWithSpeakers(ChannelFormat::Surround51, 0.0, center, states), {});
	states.at(Speaker::C) = 0;

	// Disabled: left out of the panning, so at the center the power goes to L and R at -3 dB.
	states.at(Speaker::C) = SpeakerStates::Disabled;
	check(pannedWithSpeakers(ChannelFormat::Surround51, 0.0, center, states), {{"L", g_minus3}, {"R", g_minus3}});
	// A source moving across the middle with C disabled moves smoothly from L to R, without a jump.
	for (const double pan : {-0.01, 0.01})
	{
		INFO("pan " << pan);
		const auto moving = pannedWithSpeakers(ChannelFormat::Surround51, pan, center, states);
		REQUIRE(moving.count("L") == 1);
		REQUIRE(moving.count("R") == 1);
		CHECK(power(moving) == Approx(1.0).margin(1e-9));
		CHECK(std::min(moving.at("L"), moving.at("R")) > 0.69);
		if (pan < 0.0)
			CHECK(moving.at("L") > moving.at("R"));
		else
			CHECK(moving.at("R") > moving.at("L"));
	}
	states.at(Speaker::C) = 0;

	// A source between L and C, L disabled: C takes all the power.
	states.at(Speaker::L) = SpeakerStates::Disabled;
	const auto between = pannedWithSpeakers(ChannelFormat::Surround51, -0.5, center, states);
	check(between, {{"C", 1.0}});
	CHECK(power(between) == Approx(1.0).margin(1e-9));
	states.at(Speaker::L) = 0;

	// Soloed: only the soloed speakers play, at their own gains; several may be soloed. Solo only silences, it
	// doesn't raise the soloed speaker's gain.
	states.at(Speaker::Ls) = SpeakerStates::Solo;
	check(pannedWithSpeakers(ChannelFormat::Surround51, 0.0, atRear, states), {{"Ls", g_minus3}});
	states.at(Speaker::Rs) = SpeakerStates::Solo;
	check(pannedWithSpeakers(ChannelFormat::Surround51, 0.0, atRear, states), {{"Ls", g_minus3}, {"Rs", g_minus3}});
	// A disabled speaker is left out of the panning, so Rs alone carries the power.
	states.at(Speaker::Ls) = static_cast<uint8_t>(SpeakerStates::Solo | SpeakerStates::Disabled);
	const auto soloed = pannedWithSpeakers(ChannelFormat::Surround51, 0.0, atRear, states);
	check(soloed, {{"Rs", 1.0}});
	CHECK(power(soloed) == Approx(1.0).margin(1e-9));
	// Solo and mute don't move a source that plays elsewhere onto the soloed speaker.
	states = {};
	states.at(Speaker::C) = SpeakerStates::Disabled;
	states.at(Speaker::Rs) = SpeakerStates::Solo;
	check(pannedWithSpeakers(ChannelFormat::Surround51, 0.0, center, states), {});
	states = {};

	// LFE takes no part in the power: muting or disabling it silences it alone.
	SurroundPan withLfe;
	withLfe.lfe = 100.0;
	states.at(Speaker::Lfe) = SpeakerStates::Mute;
	check(pannedWithSpeakers(ChannelFormat::Surround51, 0.0, withLfe, states), {{"C", 1.0}});
	states.at(Speaker::Lfe) = SpeakerStates::Disabled;
	check(pannedWithSpeakers(ChannelFormat::Surround51, 0.0, withLfe, states), {{"C", 1.0}});
	states = {};
	check(pannedWithSpeakers(ChannelFormat::Surround51, 0.0, withLfe, states), {{"C", 1.0}, {"LFE", 1.0}});

	// All speakers disabled: silence.
	for (const Speaker speaker : speakers(ChannelFormat::Surround51))
		states.at(speaker) = SpeakerStates::Disabled;
	check(pannedWithSpeakers(ChannelFormat::Surround51, 0.0, center, states), {});

	// Ambisonics has no speakers to solo, mute or disable: its states don't change the components.
	states = {};
	for (const Speaker speaker : speakers(ChannelFormat::Ambisonics1))
		states.at(speaker) = static_cast<uint8_t>(SpeakerStates::Mute | SpeakerStates::Disabled | SpeakerStates::Solo);
	check(pannedWithSpeakers(ChannelFormat::Ambisonics1, 0.0, center, states),
		panned(ChannelFormat::Ambisonics1, 0.0, center));
}

TEST_CASE("the panner's Object Mode zones, Speaker Snap and Object Size shape the gains (p. 854)", "[unit]")
{
	const auto zones = [](std::initializer_list<ObjectZone> active)
	{
		uint8_t mask = 0;
		for (const ObjectZone zone : active)
			mask |= static_cast<uint8_t>(zone);
		return mask;
	};
	SurroundPan settings;
	// With front zones active only, a source at the rear plays on the front speakers.
	settings.objectZones = zones({ObjectZone::Front});
	settings.front = -1.0;
	check(panned(ChannelFormat::Surround51, 1.0, settings), {{"R", 1.0}});
	// A center front source stays at C; the rear speakers are silent.
	check(panned(ChannelFormat::Surround51, 0.0, settings), {{"C", 1.0}});
	settings = {};
	settings.objectZones = zones({ObjectZone::Rear});
	check(panned(ChannelFormat::Surround51, 0.0, settings), {{"Ls", g_minus3}, {"Rs", g_minus3}});
	// Left and right are the side walls, including their top speakers.
	settings = {};
	settings.objectZones = zones({ObjectZone::Left});
	check(panned(ChannelFormat::Surround71, -1.0, settings), {{"Sl", 1.0}});
	settings.height = 1.0;
	check(panned(ChannelFormat::Surround712, -1.0, settings), {{"Tsl", 1.0}});
	// Front zones include the top front speakers.
	settings = {};
	settings.objectZones = zones({ObjectZone::Front});
	settings.height = 1.0;
	check(panned(ChannelFormat::Surround714, -1.0, settings), {{"Tfl", 1.0}});
	// No active zone leaves the directional speakers silent; LFE is not a speaker zone and keeps its level.
	settings = {};
	settings.objectZones = 0;
	settings.lfe = 50.0;
	check(panned(ChannelFormat::Surround51, 0.0, settings), {{"LFE", 0.5}});

	// Speaker Snap places the source on the active speaker closest to its position, at full power.
	settings = {};
	settings.speakerSnap = true;
	settings.front = 0.0;
	check(panned(ChannelFormat::Surround51, 0.0, settings), {{"C", 1.0}});
	check(panned(ChannelFormat::Surround51, 0.9, settings), {{"R", 1.0}});
	// It snaps to an active speaker only, and Object Size does not apply while it is on.
	settings.objectZones = zones({ObjectZone::Front});
	settings.front = -1.0;
	settings.objectSize = 100.0;
	check(panned(ChannelFormat::Surround51, -1.0, settings), {{"L", 1.0}});
	// Each side of a stereo source snaps on its own.
	settings = {};
	settings.speakerSnap = true;
	settings.front = 0.0;
	check(panned(ChannelFormat::Surround51, 0.0, settings, 2, 0), {{"L", 1.0}});
	check(panned(ChannelFormat::Surround51, 0.0, settings, 2, 1), {{"R", 1.0}});

	// Object Size spreads the power from the point panning towards an even share of the active speakers.
	settings = {};
	settings.objectSize = 50.0;
	const double fifth = std::sqrt(1.0 / 5.0);
	check(panned(ChannelFormat::Surround51, 0.0, settings),
		{{"L", std::sqrt(0.1)}, {"R", std::sqrt(0.1)}, {"C", std::sqrt(0.6)}, {"Ls", std::sqrt(0.1)},
			{"Rs", std::sqrt(0.1)}});
	settings.objectSize = 100.0;
	check(panned(ChannelFormat::Surround51, 0.0, settings),
		{{"L", fifth}, {"R", fifth}, {"C", fifth}, {"Ls", fifth}, {"Rs", fifth}});
	// The active speakers take the share, and the power stays 1.
	settings = {};
	settings.objectSize = 100.0;
	settings.objectZones = zones({ObjectZone::Front});
	const double third = std::sqrt(1.0 / 3.0);
	check(panned(ChannelFormat::Surround51, 1.0, settings), {{"L", third}, {"R", third}, {"C", third}});
	CHECK(power(panned(ChannelFormat::Surround51, 1.0, settings)) == Approx(1.0).margin(1e-9));
}

TEST_CASE("Ambisonics is encoded as AmbiX: ACN order, SN3D", "[unit]")
{
	// Front, left and up are +1 in X (ACN 3), Y (ACN 1) and Z (ACN 2), with W (ACN 0) at 1.
	SurroundPan settings;
	check(panned(ChannelFormat::Ambisonics1, 0.0, settings), {{"ACN0", 1.0}, {"ACN3", 1.0}});
	settings.front = 0.0;
	check(panned(ChannelFormat::Ambisonics1, -1.0, settings), {{"ACN0", 1.0}, {"ACN1", 1.0}});
	settings.height = 1.0;
	check(panned(ChannelFormat::Ambisonics1, 0.0, settings), {{"ACN0", 1.0}, {"ACN2", 1.0}});
	settings.height = -1.0;
	check(panned(ChannelFormat::Ambisonics1, 0.0, settings), {{"ACN0", 1.0}, {"ACN2", -1.0}});
	// At the listener it has no direction, nor has a source of the full size.
	settings.height = 0.0;
	check(panned(ChannelFormat::Ambisonics3, 0.0, settings), {{"ACN0", 1.0}});
	settings = {};
	settings.sourceSize = 100.0;
	check(panned(ChannelFormat::Ambisonics3, 1.0, settings), {{"ACN0", 1.0}});

	// With SN3D the power of every order's components sums to 1 in every direction, through the fourth order.
	settings = {0.3, 1.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0};
	SurroundGains gains{};
	surroundGains(ChannelFormat::Ambisonics4, 1, -0.7, settings, gains);
	const size_t orders[] = {0, 1, 4, 9, 16, 25};
	for (size_t order = 0; order < 5; ++order)
	{
		INFO("order " << order);
		double sum = 0.0;
		for (size_t c = orders[order]; c < orders[order + 1]; ++c)
			sum += static_cast<double>(gains[0][c]) * gains[0][c];
		CHECK(sum == Approx(1.0).margin(1e-6));
	}
	// The fourth order's zonal component is P4.
	settings = {};
	settings.front = 0.0;
	settings.height = 1.0;
	SurroundGains top{};
	surroundGains(ChannelFormat::Ambisonics4, 1, 0.0, settings, top);
	CHECK(top[0][20] == Approx(1.0).margin(1e-6));

	// A lower order plays into a higher one component by component.
	const std::vector<float> wider = conversionGains(ChannelFormat::Ambisonics1, ChannelFormat::Ambisonics2, 1.0);
	REQUIRE(wider.size() == 36);
	for (size_t i = 0; i < wider.size(); ++i)
		CHECK(wider[i] == (i % 4 == i / 4 ? 1.0f : 0.0f));
}

TEST_CASE("Ambisonics converts between AmbiX and FuMa up to the third order", "[unit]")
{
	RotationGains toAmbiX{};
	RotationGains toFuMa{};
	ambisonicsFuMaGains(1, true, toAmbiX);
	ambisonicsFuMaGains(1, false, toFuMa);
	// FuMa's W is at -3 dB; X, Y and Z follow W in the order W X Y Z, while AmbiX is W Y Z X.
	CHECK(toFuMa[0][0] == Approx(std::sqrt(0.5)).margin(1e-6));
	CHECK(toFuMa[1][3] == Approx(1.0).margin(1e-6));
	CHECK(toFuMa[2][1] == Approx(1.0).margin(1e-6));
	CHECK(toFuMa[3][2] == Approx(1.0).margin(1e-6));
	CHECK(toAmbiX[0][0] == Approx(std::sqrt(2.0)).margin(1e-6));
	CHECK(toAmbiX[3][1] == Approx(1.0).margin(1e-6));
	CHECK(toAmbiX[1][2] == Approx(1.0).margin(1e-6));
	CHECK(toAmbiX[2][3] == Approx(1.0).margin(1e-6));
	// FuMa's channel order for orders 1 to 3, as ACN indices.
	constexpr std::array<size_t, 16> fuMaToAcn = {0, 3, 1, 2, 6, 7, 5, 8, 4, 12, 13, 11, 14, 10, 15, 9};
	// Each maxN weight is 1 over the component's largest amplitude over the sphere, measured over directions all
	// around it; W alone is at -3 dB.
	std::array<double, 16> largest{};
	largest.fill(0.0);
	for (int elevation = -90; elevation <= 90; ++elevation)
		for (int azimuth = 0; azimuth < 360; azimuth += 2)
		{
			const double el = elevation * g_pi / 180.0;
			const double az = azimuth * g_pi / 180.0;
			const double x = std::sin(az) * std::cos(el);
			const double y = std::cos(az) * std::cos(el);
			const double z = std::sin(el);
			const double reach = std::max({std::abs(x), std::abs(y), std::abs(z)});
			SurroundPan settings;
			settings.front = y / reach;
			settings.height = z / reach;
			SurroundGains gains{};
			surroundGains(ChannelFormat::Ambisonics3, 1, x / reach, settings, gains);
			for (size_t c = 1; c < 16; ++c)
				largest[c] = std::max(largest[c], std::abs(static_cast<double>(gains[0][c])));
		}
	const auto weight = [&largest](size_t acn) { return acn == 0 ? std::sqrt(0.5) : 1.0 / largest[acn]; };
	for (int order = 1; order <= 3; ++order)
	{
		ambisonicsFuMaGains(order, false, toFuMa);
		ambisonicsFuMaGains(order, true, toAmbiX);
		const auto count = static_cast<size_t>(order + 1) * static_cast<size_t>(order + 1);
		for (size_t fuMa = 0; fuMa < count; ++fuMa)
		{
			const size_t acn = fuMaToAcn[fuMa];
			INFO("order " << order << " FuMa " << fuMa << " ACN " << acn);
			CHECK(toFuMa[fuMa][acn] == Approx(weight(acn)).margin(2e-3));
			CHECK(toAmbiX[acn][fuMa] == Approx(1.0 / weight(acn)).margin(2e-3));
		}
	}
	// AmbiX -> FuMa -> AmbiX is the identity for every order FuMa has.
	for (const int order : {1, 2, 3})
	{
		RotationGains forward{};
		RotationGains back{};
		ambisonicsFuMaGains(order, false, forward);
		ambisonicsFuMaGains(order, true, back);
		const auto count = static_cast<size_t>(order + 1) * static_cast<size_t>(order + 1);
		for (size_t to = 0; to < count; ++to)
			for (size_t from = 0; from < count; ++from)
			{
				double sum = 0.0;
				for (size_t c = 0; c < count; ++c)
					sum += static_cast<double>(back[to][c]) * forward[c][from];
				CHECK(sum == Approx(to == from ? 1.0 : 0.0).margin(1e-6));
			}
	}
	// The fourth order has no FuMa channels and passes unchanged.
	RotationGains fourth{};
	ambisonicsFuMaGains(4, false, fourth);
	for (size_t c = 0; c < 25; ++c)
		CHECK(fourth[c][c] == Approx(1.0f));
}

TEST_CASE("decoded Ambisonics plays a source from its direction, more sharply with a higher order", "[unit]")
{
	const ChannelFormat orders[] = {
		ChannelFormat::Ambisonics1, ChannelFormat::Ambisonics2, ChannelFormat::Ambisonics3, ChannelFormat::Ambisonics4};
	const std::vector<Speaker>& layout = speakers(ChannelFormat::Surround51);
	for (size_t s = 0; s < layout.size(); ++s)
	{
		if (layout[s] == Speaker::Lfe)
			continue;
		double sharpness = 0.0;
		const RoomPosition at = speakerPosition(layout[s]);
		SurroundPan settings;
		settings.front = at.y;
		for (const ChannelFormat order : orders)
		{
			INFO(speakerName(layout[s]) << " through " << formatName(order));
			const std::vector<double> gains = decoded(order, ChannelFormat::Surround51, at.x, settings);
			CHECK(gains[3] == 0.0); // LFE
			double sum = 0.0;
			for (size_t other = 0; other < gains.size(); ++other)
			{
				sum += gains[other] * gains[other];
				if (other != s)
					CHECK(gains[other] < gains[s]);
			}
			CHECK(gains[s] * gains[s] / sum > sharpness);
			sharpness = gains[s] * gains[s] / sum;
		}
	}
	// Left and right mirror each other in stereo; the middle is even; mono is W.
	SurroundPan side;
	side.front = 0.0;
	const std::vector<double> left = decoded(ChannelFormat::Ambisonics3, ChannelFormat::Stereo, -1.0, side);
	const std::vector<double> right = decoded(ChannelFormat::Ambisonics3, ChannelFormat::Stereo, 1.0, side);
	CHECK(left[0] == Approx(right[1]));
	CHECK(left[0] > 4.0 * std::abs(left[1]));
	const std::vector<double> front = decoded(ChannelFormat::Ambisonics3, ChannelFormat::Stereo, 0.0, {});
	CHECK(front[0] == Approx(front[1]));
	CHECK(front[0] == Approx(g_minus3).epsilon(0.15));
	CHECK(decoded(ChannelFormat::Ambisonics2, ChannelFormat::Mono, 0.4, side)[0] == Approx(1.0));
}

TEST_CASE("turning the head turns the sound field the other way, exactly", "[unit]")
{
	const auto encoded = [](double x, double y, double z)
	{
		SurroundPan settings;
		settings.front = y;
		settings.height = z;
		SurroundGains gains{};
		surroundGains(ChannelFormat::Ambisonics3, 1, x, settings, gains);
		return gains[0];
	};
	const auto turned = [](const std::array<float, g_maxFormatSpeakers>& field, double yaw, double pitch, double roll)
	{
		const RotationGains gains = ambisonicsRotation(yaw, pitch, roll);
		std::array<double, g_maxFormatSpeakers> result{};
		for (size_t to = 0; to < result.size(); ++to)
			for (size_t from = 0; from < result.size(); ++from)
				result[to] += static_cast<double>(gains[to][from]) * field[from];
		return result;
	};
	const auto same = [](const std::array<double, g_maxFormatSpeakers>& actual,
						  const std::array<float, g_maxFormatSpeakers>& expected)
	{
		for (size_t c = 0; c < actual.size(); ++c)
		{
			INFO("ACN " << c);
			CHECK(actual[c] == Approx(expected[c]).margin(1e-5));
		}
	};
	const auto front = encoded(0.0, 1.0, 0.0);
	same(turned(encoded(0.3, 1.0, -0.6), 0.0, 0.0, 0.0), encoded(0.3, 1.0, -0.6));
	same(turned(encoded(1.0, 0.0, 0.0), 90.0, 0.0, 0.0), front); // what was at the right is in front
	same(turned(encoded(0.0, 0.0, 1.0), 0.0, 90.0, 0.0), front); // and what was above
	same(turned(encoded(0.0, 0.0, 1.0), 0.0, 0.0, 90.0), encoded(-1.0, 0.0, 0.0));
	same(turned(encoded(1.0, 1.0, 0.0), -45.0, 0.0, 0.0), encoded(1.0, 0.0, 0.0));
	// Looking to the right and then up: what was above is in front.
	same(turned(encoded(0.0, 0.0, 1.0), 90.0, 90.0, 0.0), front);

	// The fourth order's components turn into each other exactly as the lower orders do.
	const auto encoded4 = [](double x, double y, double z)
	{
		SurroundPan settings;
		settings.front = y;
		settings.height = z;
		SurroundGains gains{};
		surroundGains(ChannelFormat::Ambisonics4, 1, x, settings, gains);
		return gains[0];
	};
	const auto turned4 = [](const std::array<float, g_maxFormatSpeakers>& field, double yaw, double pitch)
	{
		const RotationGains gains = ambisonicsRotation(yaw, pitch, 0.0);
		std::array<double, g_maxFormatSpeakers> result{};
		for (size_t to = 0; to < result.size(); ++to)
			for (size_t from = 0; from < result.size(); ++from)
				result[to] += static_cast<double>(gains[to][from]) * field[from];
		return result;
	};
	const auto same4 = [](const std::array<double, g_maxFormatSpeakers>& actual,
						   const std::array<float, g_maxFormatSpeakers>& expected)
	{
		for (size_t c = 0; c < actual.size(); ++c)
		{
			INFO("ACN " << c);
			CHECK(actual[c] == Approx(expected[c]).margin(1e-5));
		}
	};
	same4(turned4(encoded4(0.3, 1.0, -0.6), 0.0, 0.0), encoded4(0.3, 1.0, -0.6));
	same4(turned4(encoded4(1.0, 0.0, 0.0), 90.0, 0.0), encoded4(0.0, 1.0, 0.0));
	same4(turned4(encoded4(0.0, 0.0, 1.0), 0.0, 90.0), encoded4(0.0, 1.0, 0.0));
}

TEST_CASE("a mono channel is panned on a surround bus, a 3D one and an Ambisonics one", "[integration]")
{
	Room surround("5.1");
	surround.set({{"pan", 1.0}, {"surround", {{"front", -1.0}, {"lfe", 25.0}}}});
	run(surround.client, "audio.render", {{"frames", 3000}});
	checkLevels(surround.levels(6, 500, g_frames), {0.0, 0.0, 0.0, 0.25, 0.0, 1.0});

	Room top("7.1.4");
	top.set({{"pan", -1.0}, {"surround", {{"height", 0.5}}}});
	run(top.client, "audio.render", {{"frames", 3000}});
	checkLevels(top.levels(12, 500, g_frames), {g_minus3, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, g_minus3, 0.0, 0.0, 0.0});

	Room ambisonics("3OA");
	ambisonics.set({{"pan", 0.0}, {"surround", {{"front", 0.0}, {"height", 1.0}}}});
	run(ambisonics.client, "audio.render", {{"frames", 3000}});
	std::vector<double> up(16, 0.0);
	for (const size_t component : {0, 2, 6, 12}) // the zonal harmonics
		up[component] = 1.0;
	checkLevels(ambisonics.levels(16, 500, g_frames), up);
}

TEST_CASE("the surround panner's bypass plays stereo on the front speakers", "[integration]")
{
	// Bypass leaves out the whole panner, the speaker states too (p. 821).
	Room room("5.1", "stereo");
	room.set({{"pan", 0.7}, {"panBypass", true}, {"surround", {{"front", -1.0}, {"width", 0.0}, {"lfe", 100.0}}},
		{"speakerStates", {{"L", {{"disabled", true}}}, {"Rs", {{"solo", true}}}}}});
	run(room.client, "audio.render", {{"frames", 3000}});
	checkLevels(room.levels(6, 500, g_frames), {1.0, 1.0, 0.0, 0.0, 0.0, 0.0});
}

TEST_CASE(
	"the panner's Object Mode settings are refused where wrong, undone, saved and shape the output", "[integration]")
{
	Room room("5.1");
	const auto surroundOf = [&room]
	{
		const Json project = run(room.client, "project.get");
		for (const Json& channel : project.at("channels"))
			if (channel.at("id") == room.channel)
				return channel.at("surround");
		return Json();
	};
	const Json defaults = surroundOf();
	CHECK(defaults.at("objectZones") == Json::array({"front", "rear", "left", "right"}));
	CHECK(defaults.at("speakerSnap") == false);
	CHECK(defaults.at("objectSize") == 0.0);

	// The settings apply while the track is the source track of an ADM object (p. 853).
	REQUIRE(run(room.client, "adm.createFromTracks", {{"tracks", {room.trackId}}}).at("objects").size() == 1);

	// Only the front zone is active: a source at the rear plays on the front speakers.
	int64_t at = 0;
	room.set({{"pan", 0.0}, {"surround", {{"front", -1.0}, {"objectZones", {"front"}}}}});
	run(room.client, "audio.render", {{"frames", 3000}});
	checkLevels(room.levels(6, at + 500, g_frames), {0.0, 0.0, 1.0, 0.0, 0.0, 0.0});
	at += 3000;

	// Speaker Snap plays the source on the closest active speaker.
	room.set({{"pan", 0.9},
		{"surround", {{"front", 0.2}, {"objectZones", {"front", "rear", "left", "right"}}, {"speakerSnap", true}}}});
	run(room.client, "audio.render", {{"frames", 3000}});
	checkLevels(room.levels(6, at + 500, g_frames), {0.0, 1.0, 0.0, 0.0, 0.0, 0.0});
	at += 3000;

	// Object Size spreads the source over all active speakers at constant power.
	room.set({{"pan", 0.0}, {"surround", {{"front", 1.0}, {"speakerSnap", false}, {"objectSize", 100.0}}}});
	run(room.client, "audio.render", {{"frames", 3000}});
	const double fifth = std::sqrt(1.0 / 5.0);
	checkLevels(room.levels(6, at + 500, g_frames), {fifth, fifth, fifth, 0.0, fifth, fifth});

	const Json surround = {{"objectZones", {"middle"}}};
	CHECK_THAT(reject(room.client, "channel.set", {{"channel", room.channel}, {"surround", surround}}),
		ContainsSubstring("objectZones"));
	CHECK_THAT(
		reject(room.client, "channel.set", {{"channel", room.channel}, {"surround", {{"objectZones", Json::array()}}}}),
		ContainsSubstring("objectZones"));
	CHECK_THAT(reject(room.client, "channel.set", {{"channel", room.channel}, {"surround", {{"objectSize", 150.0}}}}),
		ContainsSubstring("objectSize"));
	CHECK_THAT(reject(room.client, "channel.set", {{"channel", room.channel}, {"surround", {{"speakerSnap", 3.0}}}}),
		ContainsSubstring("speakerSnap"));

	room.set({{"surround", {{"objectZones", {"left"}}, {"speakerSnap", true}, {"objectSize", 25.0}}}});
	const Json changed = surroundOf();
	CHECK(changed.at("objectZones") == Json::array({"left"}));
	CHECK(changed.at("speakerSnap") == true);
	CHECK(changed.at("objectSize") == 25.0);
	run(room.client, "history.undo");
	const Json undone = surroundOf();
	CHECK(undone.at("objectZones") == Json::array({"front", "rear", "left", "right"}));
	CHECK(undone.at("speakerSnap") == false);
	CHECK(undone.at("objectSize") == 100.0);
	run(room.client, "history.redo");
	CHECK(surroundOf() == changed);

	const gnubase::test::TempDir dir;
	const std::string file = (dir.path() / "object-mode.dawproject").u8string();
	const Json project = run(room.client, "project.get");
	run(room.client, "project.save", {{"path", file}});
	run(room.client, "project.new");
	run(room.client, "project.load", {{"path", file}});
	CHECK(run(room.client, "project.get") == project);
}

TEST_CASE("the panner's Object Mode stops applying when the track is no longer an object's source", "[integration]")
{
	Room room("5.1");
	const auto zonesOf = [&room]
	{
		const Json project = run(room.client, "project.get");
		for (const Json& channel : project.at("channels"))
			if (channel.at("id") == room.channel)
				return channel.at("surround").at("objectZones");
		return Json();
	};
	int64_t at = 0;
	// Saved without an object, the settings don't reach the audio: the rear source plays on the rear speakers.
	room.set({{"pan", 0.0}, {"surround", {{"front", -1.0}, {"objectZones", {"front"}}}}});
	run(room.client, "audio.render", {{"frames", 3000}});
	checkLevels(room.levels(6, at + 500, g_frames), {0.0, 0.0, 0.0, 0.0, g_minus3, g_minus3});
	at += 3000;

	// As an object's source track the front zone applies.
	const Json structure = run(room.client, "adm.createFromTracks", {{"tracks", {room.trackId}}});
	const ObjectId object = structure.at("objects").at(0).at("id").get<ObjectId>();
	run(room.client, "audio.render", {{"frames", 3000}});
	checkLevels(room.levels(6, at + 500, g_frames), {0.0, 0.0, 1.0, 0.0, 0.0, 0.0});
	at += 3000;

	// Removing the object restores the plain panner and keeps the saved values for the next time.
	run(room.client, "adm.remove", {{"objects", {object}}});
	CHECK(zonesOf() == Json::array({"front"}));
	run(room.client, "audio.render", {{"frames", 3000}});
	checkLevels(room.levels(6, at + 500, g_frames), {0.0, 0.0, 0.0, 0.0, g_minus3, g_minus3});
	at += 3000;

	// Undo makes the track an object's source again, with the saved zone.
	run(room.client, "history.undo");
	run(room.client, "audio.render", {{"frames", 3000}});
	checkLevels(room.levels(6, at + 500, g_frames), {0.0, 0.0, 1.0, 0.0, 0.0, 0.0});
}

TEST_CASE("the panner's Object Mode changes glide while playing", "[integration]")
{
	const auto largestStep = [](Room& room, int channels, int64_t frames)
	{
		double most = 0.0;
		double peak = 0.0;
		for (int c = 0; c < channels; ++c)
		{
			const std::vector<float> samples = room.output(2 + c, 0, frames);
			for (size_t i = 0; i < samples.size(); ++i)
			{
				peak = std::max(peak, static_cast<double>(std::abs(samples[i])));
				if (i > 0)
					most = std::max(most, static_cast<double>(std::abs(samples[i] - samples[i - 1])));
			}
		}
		return std::pair{most, peak};
	};
	const auto checkGlide = [](const std::pair<double, double>& steps)
	{
		const auto [most, peak] = steps;
		INFO("peak " << peak << " step " << most);
		const double steepest = peak * (2.0 * g_pi * 1000.0 / 48000.0);
		CHECK(peak > 0.1);
		CHECK(most < steepest + (peak * 0.02) + 0.01);
	};
	{
		// Dragging Object Size spreads the source smoothly over the active speakers.
		Room room("5.1", "mono", 1000.0);
		run(room.client, "adm.createFromTracks", {{"tracks", {room.trackId}}});
		room.set({{"pan", 0.0}, {"surround", {{"front", 1.0}, {"objectSize", 0.0}}}});
		run(room.client, "transport.play");
		run(room.client, "audio.render", {{"frames", 4092}}); // the 1 kHz sine at a peak
		for (const double size : {100.0, 0.0, 100.0, 0.0})
		{
			room.set({{"surround", {{"objectSize", size}}}});
			run(room.client, "audio.render", {{"frames", 192}});
		}
		run(room.client, "transport.stop");
		checkGlide(largestStep(room, 6, 4092 + (4 * 192)));
	}
	{
		// With Speaker Snap on, an automated position moving to another speaker glides there.
		Room room("5.1", "mono", 1000.0);
		run(room.client, "adm.createFromTracks", {{"tracks", {room.trackId}}});
		room.set({{"pan", -1.0}, {"surround", {{"front", 1.0}, {"speakerSnap", true}}}});
		run(room.client, "track.set", {{"track", room.trackId}, {"timeBase", "linear"}});
		const ObjectId lane =
			run(room.client, "automationLane.add", {{"track", room.trackId}, {"target", {{"type", "pan"}}}})
				.at("lane")
				.at("id")
				.get<ObjectId>();
		run(room.client, "automationPoint.add",
			{{"lane", lane}, {"points", {{{"position", 0}, {"value", -1.0}}, {{"position", 24048}, {"value", 1.0}}}}});
		run(room.client, "transport.play");
		run(room.client, "audio.render", {{"frames", 24048}});
		run(room.client, "transport.stop");
		checkGlide(largestStep(room, 6, 24048));
	}
}

TEST_CASE("the surround panner's parameters are listed where it is, and its automation plays", "[integration]")
{
	Room room("5.1");
	const auto surroundParameters = [&]
	{
		int count = 0;
		const Json list = run(room.client, "parameter.list", {{"channel", room.channel}});
		for (const Json& parameter : list.at("parameters"))
			if (parameter.at("target").at("type") == "strip" &&
				isSurroundPan(parameter.at("target").at("parameter").get<uint32_t>()))
				++count;
		return count;
	};
	// The panner's twelve settings of g_pannerFieldCount, the Field Size 114 last of them, which only an Ambisonics
	// destination hears (p. 857).
	CHECK(surroundParameters() == 12);

	// From the front to the rear over half a second, on the left side.
	const Json target = {{"type", "strip"}, {"parameter", StripParameter::SurroundFront}};
	const ObjectId lane = run(room.client, "automationLane.add", {{"track", room.trackId}, {"target", target}})
							  .at("lane")
							  .at("id")
							  .get<ObjectId>();
	run(room.client, "track.set", {{"track", room.trackId}, {"timeBase", "linear"}});
	run(room.client, "automationPoint.add",
		{{"lane", lane}, {"points", {{{"position", 0}, {"value", 1.0}}, {{"position", 24000}, {"value", -1.0}}}}});
	room.set({{"pan", -1.0}});
	run(room.client, "transport.play");
	run(room.client, "audio.render", {{"frames", 30000}});
	const std::vector<float> front = room.output(2, 0, 30000);
	const std::vector<float> rear = room.output(6, 0, 30000);
	const auto peak = [](const std::vector<float>& samples, size_t from)
	{
		float highest = 0.0f;
		for (size_t i = from; i < from + 200; ++i)
			highest = std::max(highest, std::abs(samples[i]));
		return static_cast<double>(highest);
	};
	CHECK(peak(front, 200) == Approx(0.5).margin(0.005));
	CHECK(peak(rear, 200) < 0.02);
	CHECK(peak(front, 11900) == Approx(0.5 * g_minus3).margin(0.01));
	CHECK(peak(rear, 11900) == Approx(0.5 * g_minus3).margin(0.01));
	CHECK(peak(front, 25000) < 1e-4);
	CHECK(peak(rear, 25000) == Approx(0.5).margin(0.005));
	// Without steps: no sample is further from the last one than the sine itself goes.
	const double steepest = 0.5 * 2.0 * 3.14159265 * 441.0 / 48000.0;
	double most = 0.0;
	for (size_t i = 1; i < front.size(); ++i)
		most = std::max({most, static_cast<double>(std::abs(front[i] - front[i - 1])),
			static_cast<double>(std::abs(rear[i] - rear[i - 1]))});
	CHECK(most < steepest * 1.05);

	// On a stereo destination the channel has the ordinary panner, and the parameters go.
	const Json project = run(room.client, "project.get");
	for (const Json& bus : project.at("busses"))
		if (bus.at("mainMix") == true)
			room.set({{"output", bus.at("id")}});
	CHECK(surroundParameters() == 0);
}

TEST_CASE("a surround panner change while playing glides", "[integration]")
{
	Room room("5.1");
	room.set({{"pan", -1.0}});
	run(room.client, "transport.play");
	run(room.client, "audio.render", {{"frames", 4800}});
	room.set({{"surround", {{"front", -1.0}}}});
	run(room.client, "audio.render", {{"frames", 4800}});
	checkLevels(room.levels(6, 6000, g_frames), {0.0, 0.0, 0.0, 0.0, 1.0, 0.0});
	const std::vector<float> front = room.output(2, 0, 9600);
	double most = 0.0;
	for (size_t i = 1; i < front.size(); ++i)
		most = std::max(most, static_cast<double>(std::abs(front[i] - front[i - 1])));
	CHECK(most < 0.05); // the sine's steepest is 0.029; a jump from its peak would be 0.5
}

TEST_CASE("a channel's speaker buttons glide the panner's gains", "[integration]")
{
	// A mute, a solo or a disabled speaker changes the panner's gains, which the destination keeps in its graph: they
	// glide over 5 ms, as the other panner settings do (reference manual p. 829).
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
	Room room("5.1");
	room.set({{"pan", 0.0}});
	run(room.client, "transport.play");
	run(room.client, "audio.render", {{"frames", 4800}});
	checkLevels(room.levels(6, 1000, g_frames), {0.0, 0.0, 1.0, 0.0, 0.0, 0.0}); // C alone
	// Muting C takes its gain from 1 to 0.
	room.set({{"speakerStates", {{"C", {{"mute", true}}}}}});
	run(room.client, "audio.render", {{"frames", 4800}});
	checkGlided(room.output(4, 4700, 3000));
	checkLevels(room.levels(6, 7000, g_frames), {0.0, 0.0, 0.0, 0.0, 0.0, 0.0});
	// Disabling C spreads its share over L and R, which glides too.
	room.set({{"speakerStates", {{"C", {{"mute", false}, {"disabled", true}}}}}});
	run(room.client, "audio.render", {{"frames", 4800}});
	for (const int channel : {2, 3})
		checkGlided(room.output(channel, 9500, 3000));
	checkLevels(room.levels(6, 12000, g_frames), {g_minus3, g_minus3, 0.0, 0.0, 0.0, 0.0});
}

TEST_CASE("the surround panner's glide ends where it goes while the volume glides on", "[integration]")
{
	Room room("5.1");
	room.set({{"pan", -1.0}});
	run(room.client, "track.set", {{"track", room.trackId}, {"timeBase", "linear"}});
	const Json lane =
		run(room.client, "automationLane.add", {{"track", room.trackId}, {"target", {{"type", "volume"}}}})
			.at("lane")
			.at("id");
	run(room.client, "automationPoint.add",
		{{"lane", lane}, {"points", {{{"position", 0}, {"value", 0.0}}, {{"position", 9600}, {"value", -12.0}}}}});
	run(room.client, "transport.play");
	run(room.client, "audio.render", {{"frames", 4800}});
	room.set({{"surround", {{"front", -1.0}}}});
	run(room.client, "audio.render", {{"frames", 4800}});
	const std::vector<float> front = room.output(2, 4800, 4800);
	const auto last = std::find_if(front.rbegin(), front.rend(), [](float sample) { return std::abs(sample) > 1e-6f; });
	const auto glide = static_cast<int64_t>(front.rend() - last);
	CHECK(glide > 200);
	CHECK(glide <= 240); // 5 ms
	const std::vector<float> rear = room.output(6, 9000, 600);
	CHECK(*std::max_element(rear.begin(), rear.end()) < 0.15f); // 0.5 at -12 dB
	CHECK(*std::max_element(rear.begin(), rear.end()) > 0.12f);
}

TEST_CASE(
	"the surround panner is saved, undone and linked with the pan, and refused where there is none", "[integration]")
{
	Room room("7.1.2", "stereo");
	const ObjectId other = run(room.client, "track.add", {{"type", "audio"}}).at("channel").at("id").get<ObjectId>();
	const Json before = room.set({{"surround", {{"front", 0.5}}}});
	const Json changed = room.set({{"surround",
		{{"front", 0.25}, {"height", 1.0}, {"width", 50.0}, {"rotation", -45.0}, {"heightDivergence", 10.0}}}});
	CHECK(changed.at("surround").at("height") == 1.0);
	CHECK(changed.at("surround").at("lfe") == 0.0);
	run(room.client, "history.undo");
	const auto channel = [&](ObjectId id)
	{
		const Json project = run(room.client, "project.get");
		for (const Json& each : project.at("channels"))
			if (each.at("id") == id)
				return each;
		return Json();
	};
	CHECK(channel(room.channel) == before);
	run(room.client, "history.redo");
	CHECK(channel(room.channel) == changed);

	const gnubase::test::TempDir dir;
	const std::string file = (dir.path() / "room.dawproject").u8string();
	const Json project = run(room.client, "project.get");
	run(room.client, "project.save", {{"path", file}});
	run(room.client, "project.new");
	run(room.client, "project.load", {{"path", file}});
	CHECK(run(room.client, "project.get") == project);

	run(room.client, "linkGroup.add", {{"channels", {room.channel, other}}, {"pan", true}});
	room.set({{"surround", {{"front", 0.0}}}});
	CHECK(channel(other).at("surround").at("front").get<double>() == Approx(0.75)); // as far as the first one moved

	CHECK_THAT(reject(room.client, "channel.set", {{"channel", room.channel}, {"surround", {{"front", 1.5}}}}),
		ContainsSubstring("front"));
	const Json midi = run(room.client, "track.add", {{"type", "midi"}}).at("channel");
	CHECK_THAT(reject(room.client, "channel.set", {{"channel", midi.at("id")}, {"surround", {{"front", 0.0}}}}),
		ContainsSubstring("surround"));
	const Json busses = run(room.client, "project.get").at("busses");
	CHECK_FALSE(busses[0].contains("surround"));
	CHECK_FALSE(room.client.call("bus.set", {{"bus", room.bus}, {"surround", {{"front", 0.0}}}}).ok());
	CHECK_FALSE(
		room.client.call("automationLane.add", {{"bus", room.bus}, {"target", {{"type", "strip"}, {"parameter", 80}}}})
			.ok());
}

TEST_CASE(
	"the panner's speaker states solo, mute and disable channels, and are saved and undone (p. 829)", "[integration]")
{
	Room room("5.1");
	room.set({{"pan", 0.0}, {"surround", {{"front", -1.0}}}}); // between Ls and Rs
	// Each render appends to the capture: the levels read where the last render ended.
	int64_t at = 500;
	const auto renderAndCheck = [&](const std::vector<double>& expected)
	{
		run(room.client, "audio.render", {{"frames", 3000}});
		checkLevels(room.levels(6, at, g_frames), expected);
		at += 3000;
	};
	renderAndCheck({0.0, 0.0, 0.0, 0.0, g_minus3, g_minus3});

	// Solo Ls: only what is sent to Ls is heard.
	const Json soloed = room.set({{"speakerStates", {{"Ls", {{"solo", true}}}}}});
	CHECK(soloed.at("speakerStates").at("Ls").at("solo") == true);
	renderAndCheck({0.0, 0.0, 0.0, 0.0, g_minus3, 0.0});

	// Un-solo Ls and mute Rs: Ls plays again, Rs goes silent.
	room.set({{"speakerStates", {{"Ls", {{"solo", false}}}, {"Rs", {{"mute", true}}}}}});
	renderAndCheck({0.0, 0.0, 0.0, 0.0, g_minus3, 0.0});

	// Disabled: Ls's share goes to Rs at constant power.
	room.set({{"speakerStates", {{"Rs", {{"mute", false}}}, {"Ls", {{"disabled", true}}}}}});
	renderAndCheck({0.0, 0.0, 0.0, 0.0, 0.0, 1.0});

	// In the project, undone and saved.
	const auto channel = [&](ObjectId id)
	{
		const Json project = run(room.client, "project.get");
		for (const Json& each : project.at("channels"))
			if (each.at("id") == id)
				return each;
		return Json();
	};
	const Json withStates = channel(room.channel);
	CHECK(withStates.at("speakerStates").at("Ls").at("disabled") == true);
	run(room.client, "history.undo");
	CHECK(channel(room.channel)
			  .value("speakerStates", Json::object())
			  .value("Ls", Json::object())
			  .value("disabled", false) == false);
	run(room.client, "history.redo");
	CHECK(channel(room.channel) == withStates);

	const gnubase::test::TempDir dir;
	const std::string file = (dir.path() / "room.dawproject").u8string();
	const Json project = run(room.client, "project.get");
	run(room.client, "project.save", {{"path", file}});
	run(room.client, "project.new");
	run(room.client, "project.load", {{"path", file}});
	CHECK(run(room.client, "project.get") == project);

	// The states link with the pan, and are refused where there is no panner. A linked channel takes only the flags
	// given, so another's disabled C stays disabled when the channel solos L.
	const ObjectId other = run(room.client, "track.add", {{"type", "audio"}}).at("channel").at("id").get<ObjectId>();
	run(room.client, "channel.set", {{"channel", other}, {"speakerStates", {{"C", {{"disabled", true}}}}}});
	run(room.client, "linkGroup.add", {{"channels", {room.channel, other}}, {"pan", true}});
	room.set({{"speakerStates", {{"Ls", {{"disabled", false}}}, {"C", {{"mute", true}}}}}});
	CHECK(channel(other).at("speakerStates").at("C").at("mute") == true);
	CHECK(channel(other).at("speakerStates").at("C").at("disabled") == true);
	room.set({{"speakerStates", {{"L", {{"solo", true}}}}}});
	CHECK(channel(other).at("speakerStates").at("L").at("solo") == true);
	CHECK(channel(other).at("speakerStates").at("C").at("disabled") == true);
	// With absolute, the linked channel takes the whole state.
	room.set({{"speakerStates", {{"C", {{"disabled", false}}}}}, {"absolute", true}});
	CHECK(channel(other).at("speakerStates").at("C").at("disabled") == false);
	CHECK_THAT(
		reject(room.client, "channel.set", {{"channel", room.channel}, {"speakerStates", {{"Xx", {{"solo", true}}}}}}),
		ContainsSubstring("Xx"));
	const Json midi = run(room.client, "track.add", {{"type", "midi"}}).at("channel");
	CHECK_THAT(
		reject(room.client, "channel.set", {{"channel", midi.at("id")}, {"speakerStates", {{"L", {{"solo", true}}}}}}),
		ContainsSubstring("speaker states"));
}

TEST_CASE("a surround mix exports to one file or one per speaker", "[integration]")
{
	Room room("7.1.4");
	room.set({{"pan", 1.0}});
	const gnubase::test::TempDir dir;
	const auto exported = [&](const char* mode)
	{
		const Json job = run(room.client, "mixdown.export",
			{{"folder", dir.path().u8string()}, {"name", mode}, {"channels", {room.bus}}, {"channelMode", mode},
				{"start", 0}, {"end", 4800}})
							 .at("job");
		const Json done = gnubase::test::waitForJob(room.client, job.at("id").get<uint64_t>());
		INFO(done.dump());
		REQUIRE(done.at("state") == "done");
		return done.at("result").at("files");
	};
	const Json whole = exported("interleaved");
	REQUIRE(whole.size() == 1);
	CHECK(AudioFileReader::open(whole[0].at("path").get<std::string>())->info().channels == 12);
	CHECK(exported("split").size() == 12);
}

TEST_CASE("exports leave the head tracking at zero", "[integration]")
{
	const auto exportLevels = [](double yaw) -> std::vector<double>
	{
		Engine engine;
		Client client(engine);
		run(client, "audio.setDevice",
			{{"blockSize", 64}, {"inputChannels", 0}, {"outputChannels", 18}, {"captureSeconds", 1}});
		const gnubase::test::TempDir media;
		const gnubase::test::TempDir folder;
		gnubase::test::Audio audio;
		audio.channels = 1;
		for (int frame = 0; frame < 6000; ++frame)
			audio.samples.push_back(
				static_cast<float>(0.5 * std::sin(2.0 * g_pi * 441.0 * static_cast<double>(frame) / 48000.0)));
		const std::filesystem::path clipFile = media.path() / "tone.wav";
		gnubase::test::writeWav(clipFile, audio);
		const Json added = run(client, "media.add", {{"path", clipFile.u8string()}});
		const ObjectId clip =
			run(client, "clip.add", {{"media", added.at("media").at("id")}}).at("clip").at("id").get<ObjectId>();
		const ObjectId bus = run(client, "bus.add", {{"direction", "output"}, {"name", "Room"}, {"format", "5.1"}})
								 .at("bus")
								 .at("id")
								 .get<ObjectId>();
		const ObjectId group =
			run(client, "track.add", {{"type", "group"}, {"format", "1OA"}}).at("channel").at("id").get<ObjectId>();
		run(client, "channel.set",
			{{"channel", group}, {"output", bus}, {"surround", {{"decoderHeadTracking", true}}}});
		const Json track = run(client, "track.add", {{"type", "audio"}, {"timeBase", "linear"}, {"format", "mono"}});
		const ObjectId trackId = track.at("track").at("id").get<ObjectId>();
		const ObjectId channel = track.at("channel").at("id").get<ObjectId>();
		run(client, "channel.set",
			{{"channel", channel}, {"output", group}, {"pan", 1.0}, {"surround", {{"front", 0.0}, {"height", 0.0}}}});
		run(client, "audioEvent.add",
			{{"track", trackId}, {"clip", clip}, {"position", 0}, {"offset", 0}, {"length", 6000}});
		run(client, "headTracking.set", {{"yaw", yaw}});
		const Json job = run(client, "mixdown.export",
			{{"folder", folder.path().u8string()}, {"name", "mix"}, {"channels", {bus}}, {"channelMode", "interleaved"},
				{"start", 0}, {"end", 3000}, {"sampleFormat", "float32"}})
							 .at("job");
		const Json done = gnubase::test::waitForJob(client, job.at("id").get<uint64_t>());
		INFO(done.dump());
		REQUIRE(done.at("state") == "done");
		const std::string path = done.at("result").at("files").at(0).at("path").get<std::string>();
		const std::unique_ptr<AudioFileReader> reader = AudioFileReader::open(path);
		const AudioFileInfo info = reader->info();
		REQUIRE(info.channels == 6);
		std::vector<float> samples(static_cast<size_t>(info.frames) * 6);
		REQUIRE(reader->read(samples.data(), static_cast<size_t>(info.frames)) == static_cast<size_t>(info.frames));
		std::vector<double> levels;
		for (int c = 0; c < 6; ++c)
		{
			double sum = 0.0;
			for (int64_t frame = 500; frame < 500 + g_frames; ++frame)
			{
				const float value = samples[(static_cast<size_t>(frame) * 6) + static_cast<size_t>(c)];
				sum += static_cast<double>(value) * value;
			}
			levels.push_back(std::sqrt(sum / static_cast<double>(g_frames)) / (0.5 / std::sqrt(2.0)));
		}
		return levels;
	};
	const std::vector<double> turned = exportLevels(90.0);
	const std::vector<double> unturned = exportLevels(0.0);
	CHECK(std::accumulate(turned.begin(), turned.end(), 0.0) > 0.5);
	checkLevels(turned, unturned);
}

TEST_CASE("the Ambisonics Rotator turns an Ambisonics group channel", "[integration]")
{
	Room room("1OA");
	const Json group = run(room.client, "track.add", {{"type", "group"}, {"format", "1OA"}}).at("channel");
	run(room.client, "channel.set", {{"channel", group.at("id")}, {"output", room.bus}});
	room.set({{"output", group.at("id")}, {"pan", 1.0}, {"surround", {{"front", 0.0}}}}); // at the right
	const ObjectId slot =
		run(room.client, "plugin.insert", {{"channel", group.at("id")}, {"plugin", "builtin:ambisonicsRotator"}})
			.at("slot")
			.at("id")
			.get<ObjectId>();
	gnubase::test::waitForPlugin(room.client, slot); // until then the slot passes the audio on unchanged
	run(room.client, "parameter.set",
		{{"channel", group.at("id")}, {"target", {{"type", "plugin"}, {"slot", slot}, {"parameter", 0}}},
			{"value", 90.0}});
	run(room.client, "audio.render", {{"frames", 4000}});
	checkLevels(room.levels(4, 1500, g_frames), {1.0, 0.0, 0.0, 1.0}); // W and X: in front
}

TEST_CASE("the Ambisonics Converter converts a group channel between FuMa and AmbiX", "[integration]")
{
	const auto rendered = [](bool ambixToFuma)
	{
		Room room("1OA");
		const Json group = run(room.client, "track.add", {{"type", "group"}, {"format", "1OA"}}).at("channel");
		const ObjectId id = group.at("id").get<ObjectId>();
		run(room.client, "channel.set", {{"channel", id}, {"output", room.bus}});
		room.set({{"output", id}, {"pan", 0.0}, {"surround", {{"front", 1.0}}}});
		const ObjectId slot =
			run(room.client, "plugin.insert", {{"channel", id}, {"plugin", "builtin:ambisonicsConverter"}})
				.at("slot")
				.at("id")
				.get<ObjectId>();
		gnubase::test::waitForPlugin(room.client, slot); // until then the slot passes the audio on unchanged
		if (ambixToFuma)
			run(room.client, "parameter.set",
				{{"channel", id}, {"target", {{"type", "plugin"}, {"slot", slot}, {"parameter", 0}}}, {"value", 1.0}});
		run(room.client, "audio.render", {{"frames", 4000}});
		return room.levels(4, 1500, g_frames);
	};
	// The source is AmbiX W=1, X=1. Read as FuMa, its channel 3 is Z: the output is AmbiX W=sqrt(2), Z=1.
	const std::vector<double> fuMaToAmbiX = rendered(false);
	checkLevels(fuMaToAmbiX, {std::sqrt(2.0), 0.0, 1.0, 0.0});
	// Converting AmbiX to FuMa puts W at -3 dB and X second in FuMa's order.
	const std::vector<double> ambixToFuma = rendered(true);
	checkLevels(ambixToFuma, {std::sqrt(0.5), 1.0, 0.0, 0.0});
}

TEST_CASE("the Ambisonics decoder flips the left and right and the front and rear", "[integration]")
{
	const auto levels = [](const std::string& busFormat, double pan, double front, double height, bool leftRight,
							bool frontBack, bool topBottom)
	{
		Room room(busFormat);
		const ObjectId group = decodedGroup(room);
		room.set({{"pan", pan}, {"surround", {{"front", front}, {"height", height}}}});
		setDecoder(room, group,
			{{"decoderFlipLeftRight", leftRight}, {"decoderFlipFrontBack", frontBack},
				{"decoderFlipTopBottom", topBottom}});
		run(room.client, "audio.render", {{"frames", 3000}});
		return room.levels(channelCount(formatFromName(busFormat).value_or(ChannelFormat::Stereo)), 500, g_frames);
	};
	const std::vector<double> left = levels("5.1", -1.0, 0.0, 0.0, false, false, false);
	const std::vector<double> right = levels("5.1", 1.0, 0.0, 0.0, false, false, false);
	REQUIRE(left[0] > 0.1);
	CHECK(left[0] > 10.0 * left[1]);
	CHECK(right[1] > 10.0 * right[0]);
	const std::vector<double> flipped = levels("5.1", -1.0, 0.0, 0.0, true, false, false);
	for (const size_t c : {0, 1, 4, 5})
	{
		INFO("channel " << c);
		CHECK(flipped[c] == Approx(right[c]).margin(2e-3));
	}
	CHECK(flipped[2] == Approx(left[2]).margin(2e-3));

	// Flipping front and back turns a source in front into one at the rear.
	const std::vector<double> front = levels("5.1", 0.0, 1.0, 0.0, false, false, false);
	const std::vector<double> rear = levels("5.1", 0.0, -1.0, 0.0, false, false, false);
	const std::vector<double> turned = levels("5.1", 0.0, 1.0, 0.0, false, true, false);
	REQUIRE(front[2] > 0.5);
	CHECK(rear[4] + rear[5] > 0.1);
	for (size_t c = 0; c < 6; ++c)
	{
		INFO("channel " << c);
		CHECK(turned[c] == Approx(rear[c]).margin(2e-3));
	}

	// Flipping top and bottom on a 3D layout turns a source above into one below.
	const std::vector<double> above = levels("7.1.4", 0.0, 1.0, 1.0, false, false, false);
	const std::vector<double> below = levels("7.1.4", 0.0, 1.0, -1.0, false, false, false);
	const std::vector<double> upsideDown = levels("7.1.4", 0.0, 1.0, 1.0, false, false, true);
	for (size_t c = 0; c < above.size(); ++c)
	{
		INFO("channel " << c);
		CHECK(upsideDown[c] == Approx(below[c]).margin(2e-3));
	}
}

TEST_CASE("the Ambisonics decoder's output gain, LFE and front focus shape its output", "[integration]")
{
	const auto render = [](double lfe, double output, bool focus, double offFocus)
	{
		Room room("5.1", "mono", 50.0);
		const ObjectId group = decodedGroup(room);
		room.set({{"pan", 0.0}, {"surround", {{"front", 1.0}}}});
		setDecoder(room, group,
			{{"decoderLfe", lfe}, {"decoderOutput", output}, {"decoderFrontFocus", focus},
				{"decoderOffFocus", offFocus}, {"decoderSize", 60.0}});
		run(room.client, "audio.render", {{"frames", 4000}});
		return room.levels(6, 500, g_frames);
	};
	const std::vector<double> neutral = render(0.0, 0.0, false, -6.0);
	CHECK(neutral[2] > 0.1);
	CHECK(neutral[3] < 1e-4); // no LFE without its gain
	const std::vector<double> quieter = render(0.0, -6.0206, false, -6.0);
	for (size_t c = 0; c < 6; ++c)
	{
		INFO("channel " << c);
		CHECK(quieter[c] == Approx(neutral[c] * 0.5).margin(2e-3));
	}
	const std::vector<double> lfe = render(100.0, 0.0, false, -6.0);
	CHECK(lfe[3] > 0.05);
	for (const size_t c : {0, 1, 2, 4, 5})
	{
		INFO("channel " << c);
		CHECK(lfe[c] == Approx(neutral[c]).margin(2e-3));
	}
	// Front Focus keeps the sector in front and turns what is behind it down.
	const std::vector<double> focused = render(0.0, 0.0, true, -60.0);
	CHECK(focused[2] > 0.05);
	CHECK(focused[2] > 2.0 * (focused[4] + focused[5]));
	CHECK(focused[4] + focused[5] < neutral[4] + neutral[5]);
}

TEST_CASE("Front Focus weights the sound field before decoding on a stereo output", "[integration]")
{
	const auto render = [](bool behind, bool focus, double size, double offFocus)
	{
		Room room("stereo", "mono", 441.0);
		const ObjectId group = decodedGroup(room, "4OA");
		room.set({{"pan", 0.0}, {"surround", {{"front", behind ? -1.0 : 1.0}, {"height", 0.0}}}});
		setDecoder(room, group, {{"decoderFrontFocus", focus}, {"decoderOffFocus", offFocus}, {"decoderSize", size}});
		run(room.client, "audio.render", {{"frames", 4000}});
		const std::vector<double> levels = room.levels(2, 500, g_frames);
		return levels[0] + levels[1];
	};
	// Both stereo speakers lie outside a 40° sector, yet a source in its middle keeps far more than Off-Focus.
	const double frontOff = render(false, false, 40.0, -24.0);
	const double frontOn = render(false, true, 40.0, -24.0);
	const double rearOff = render(true, false, 40.0, -24.0);
	const double rearOn = render(true, true, 40.0, -24.0);
	const double frontRatio = frontOn / frontOff;
	const double rearRatio = rearOn / rearOff;
	INFO("front " << frontRatio << " rear " << rearRatio);
	CHECK(frontRatio > 0.4);
	CHECK(rearRatio < 0.25);
	CHECK(frontRatio > 2.0 * rearRatio);
	// With the default size both speakers are inside the sector, while a source behind the listener is lowered.
	const double defaultFrontOff = render(false, false, 90.0, -60.0);
	const double defaultFrontOn = render(false, true, 90.0, -60.0);
	const double defaultRearOff = render(true, false, 90.0, -60.0);
	const double defaultRearOn = render(true, true, 90.0, -60.0);
	CHECK(defaultFrontOn > 0.25 * defaultFrontOff);
	CHECK(defaultRearOn < 0.7 * defaultRearOff);
}

TEST_CASE("Front Focus's sector follows its size and azimuth on a stereo output", "[integration]")
{
	const auto render = [](bool focus, double size, double azimuth)
	{
		Room room("stereo", "mono", 441.0);
		const ObjectId group = decodedGroup(room, "4OA");
		room.set({{"pan", 0.0}, {"surround", {{"front", 1.0}, {"height", 0.0}}}});
		setDecoder(room, group,
			{{"decoderFrontFocus", focus}, {"decoderOffFocus", -24.0}, {"decoderSize", size},
				{"decoderAzimuth", azimuth}});
		run(room.client, "audio.render", {{"frames", 4000}});
		const std::vector<double> levels = room.levels(2, 500, g_frames);
		return levels[0] + levels[1];
	};
	// A 10° sector leaves a source in its middle clearly above Off-Focus at -24 dB.
	const double smallOff = render(false, 10.0, 0.0);
	const double smallOn = render(true, 10.0, 0.0);
	const double smallRatio = smallOn / smallOff;
	const double offGain = std::pow(10.0, -24.0 / 20.0);
	INFO("small sector " << smallRatio);
	CHECK(smallRatio > 1.5 * offGain);

	// Turning the azimuth in small steps keeps the level smooth, without the sector's edge jumping between the
	// projection's directions.
	Room room("stereo", "mono", 480.0);
	const ObjectId group = decodedGroup(room, "4OA");
	room.set({{"pan", 0.0}, {"surround", {{"front", 1.0}, {"height", 0.0}}}});
	setDecoder(room, group,
		{{"decoderFrontFocus", true}, {"decoderOffFocus", -24.0}, {"decoderSize", 40.0}, {"decoderAzimuth", 20.0}});
	int64_t at = 0;
	double previous = 0.0;
	double largest = 0.0;
	for (int step = 0; step <= 16; ++step)
	{
		if (step > 0)
			setDecoder(room, group, {{"decoderAzimuth", 20.0 + (0.25 * static_cast<double>(step))}});
		run(room.client, "audio.render", {{"frames", 1200}});
		const std::vector<double> levels = room.levels(2, at + 600, 600);
		const double level = levels[0] + levels[1];
		if (step > 0)
			largest = std::max(largest, std::abs(20.0 * std::log10(level / previous)));
		previous = level;
		at += 1200;
	}
	INFO("largest step " << largest);
	CHECK(largest < 1.0);
}

TEST_CASE("the Ambisonics decoder's switches glide while playing", "[integration]")
{
	const auto steps = [](Room& room, int8_t output, ObjectId group, const Json& change)
	{
		run(room.client, "transport.play");
		run(room.client, "audio.render", {{"frames", 4092}}); // the 1 kHz sine at a peak
		setDecoder(room, group, change);
		run(room.client, "audio.render", {{"frames", 600}});
		run(room.client, "transport.stop");
		const std::vector<float> samples = room.output(output, 0, 4692);
		double peak = 0.0;
		double most = 0.0;
		for (size_t i = 0; i < samples.size(); ++i)
		{
			peak = std::max(peak, static_cast<double>(std::abs(samples[i])));
			if (i > 0)
				most = std::max(most, static_cast<double>(std::abs(samples[i] - samples[i - 1])));
		}
		INFO("peak " << peak << " step " << most);
		const double steepest = peak * (2.0 * g_pi * 1000.0 / 48000.0);
		CHECK(peak > 0.1);
		CHECK(most < steepest + (peak * 0.02) + 0.01);
	};
	{
		Room room("5.1", "mono", 1000.0);
		const ObjectId group = decodedGroup(room);
		room.set({{"pan", 0.0}, {"surround", {{"front", 1.0}, {"height", 0.0}}}});
		steps(room, 4, group, {{"decoderFlipFrontBack", true}});
	}
	{
		Room room("5.1", "mono", 1000.0);
		const ObjectId group = decodedGroup(room);
		room.set({{"pan", 0.0}, {"surround", {{"front", 1.0}, {"height", 0.0}}}});
		setDecoder(room, group,
			{{"decoderSize", 30.0}, {"decoderOffFocus", -20.0}, {"decoderAzimuth", 90.0},
				{"decoderFrontFocus", false}});
		steps(room, 4, group, {{"decoderFrontFocus", true}});
	}
}

TEST_CASE("a graph change keeps the decoder's LFE filter running without a click", "[integration]")
{
	Room room("5.1", "mono", 60.0);
	const ObjectId group = decodedGroup(room);
	room.set({{"pan", 0.0}, {"surround", {{"front", 1.0}, {"height", 0.0}}}});
	setDecoder(room, group, {{"decoderLfe", 100.0}});
	run(room.client, "audio.render", {{"frames", 4800}});
	const std::vector<float> before = room.output(5, 4600, 200); // LFE is the bus's fourth channel, output 5
	run(room.client, "track.add", {{"type", "audio"}});
	run(room.client, "audio.render", {{"frames", 400}});
	const std::vector<float> after = room.output(5, 4800, 400);
	std::vector<float> all = before;
	all.insert(all.end(), after.begin(), after.end());
	double peak = 0.0;
	double most = 0.0;
	for (size_t i = 0; i < all.size(); ++i)
	{
		peak = std::max(peak, static_cast<double>(std::abs(all[i])));
		if (i > 0)
			most = std::max(most, static_cast<double>(std::abs(all[i] - all[i - 1])));
	}
	CHECK(peak > 0.05);
	CHECK(most < 0.02);
}

TEST_CASE(
	"a fourth-order Ambisonics channel's strip, meter and bypassed plugin handle all 25 components", "[integration]")
{
	FourOrderRoom room;
	const std::vector<std::vector<float>> plain = room.exportBus(4800, "plain");
	checkComponentsAlike(plain);
	const double plainRms = rms(plain[0], 1000, 4000);
	CHECK(plainRms > 0.1);

	// A low cut filters every component alike, including ACN 16 to 24.
	run(room.client, "channel.set",
		{{"channel", room.channel}, {"pre", {{"lowCut", {{"on", true}, {"frequency", 2000.0}, {"slope", 12}}}}}});
	const std::vector<std::vector<float>> cut = room.exportBus(4800, "cut");
	checkComponentsAlike(cut);
	CHECK(rms(cut[0], 1000, 4000) < 0.5 * plainRms);

	// The limiter lowers and delays every component alike.
	run(room.client, "channel.set",
		{{"channel", room.channel}, {"pre", {{"lowCut", {{"on", false}}}}},
			{"strip", {{"limiter", {{"on", true}, {"threshold", -12.0}, {"release", 50.0}}}}}});
	const std::vector<std::vector<float>> limited = room.exportBus(4800, "limited");
	checkComponentsAlike(limited);
	float peak = 0.0f;
	for (size_t i = 1000; i < 4000; ++i)
		peak = std::max(peak, std::abs(limited[0][i]));
	CHECK(peak < 0.26f); // -12 dB, below the 0.5 input peak
	CHECK(peak > 0.1f);

	// The channel's meter reads all 25 components.
	run(room.client, "channel.set", {{"channel", room.channel}, {"strip", {{"limiter", {{"on", false}}}}}});
	run(room.client, "transport.locate", {{"position", 0}});
	run(room.client, "transport.play");
	run(room.client, "audio.render", {{"frames", 6000}});
	run(room.client, "transport.stop");
	const Json meter = run(room.client, "meter.get", {{"channels", {room.channel}}}).at("channels").at(0);
	REQUIRE(meter.at("peak").size() == 25);
	for (size_t c = 0; c < 25; ++c)
	{
		INFO("component " << c);
		CHECK(meter.at("peak").at(c).is_number());
	}

	// A bypassed plugin with latency delays every component alike.
	FourOrderRoom other;
	const std::vector<std::vector<float>> before = other.exportBus(2000, "before");
	const ObjectId slot =
		run(other.client, "plugin.insert", {{"channel", other.channel}, {"plugin", "builtin:limiter"}})
			.at("slot")
			.at("id")
			.get<ObjectId>();
	gnubase::test::waitForPlugin(other.client, slot);
	run(other.client, "plugin.set", {{"slot", slot}, {"bypass", true}});
	run(other.client, "audio.updatePlugins");
	const Json latency = run(other.client, "channel.latency", {{"channels", {other.channel}}});
	INFO(latency.dump());
	CHECK(latency.at("channels").at(0).at("total") == 48);
	const std::vector<std::vector<float>> delayed = other.exportBus(2000, "delayed");
	checkComponentsAlike(delayed);
	// The mixdown takes the latency off its files, so the delay leaves them as they were.
	float largest = 0.0f;
	for (size_t i = 0; i < 2000; ++i)
		largest = std::max(largest, std::abs(delayed[0][i] - before[0][i]));
	CHECK(largest < 1e-5f);
}

TEST_CASE("a fourth-order Ambisonics mixdown exports 25 channels and imports onto a 4OA track", "[integration]")
{
	FourOrderRoom room;
	const std::vector<std::vector<float>> plain = room.exportBus(2000, "mix");
	const std::string path = room.lastFile;
	const Json added = run(room.client, "media.add", {{"path", path}});
	CHECK(added.at("media").at("channels") == 25);
	CHECK(added.at("media").at("length") == 2000);
	const ObjectId clip =
		run(room.client, "clip.add", {{"media", added.at("media").at("id")}}).at("clip").at("id").get<ObjectId>();
	const ObjectId bus =
		run(room.client, "bus.add", {{"direction", "output"}, {"name", "Reimported"}, {"format", "4OA"}})
			.at("bus")
			.at("id")
			.get<ObjectId>();
	const Json track = run(room.client, "track.add", {{"type", "audio"}, {"timeBase", "linear"}, {"format", "4OA"}});
	const ObjectId channel = track.at("channel").at("id").get<ObjectId>();
	run(room.client, "channel.set", {{"channel", channel}, {"output", bus}});
	run(room.client, "audioEvent.add",
		{{"track", track.at("track").at("id")}, {"clip", clip}, {"position", 0}, {"offset", 0}, {"length", 2000}});
	const std::vector<std::vector<float>> played = room.exportBus(bus, 2000, "reimported");
	checkComponentsAlike(played);
	for (size_t c = 0; c < 25; ++c)
	{
		INFO("component " << c);
		REQUIRE(played[c].size() == plain[c].size());
		float largest = 0.0f;
		for (size_t i = 0; i < played[c].size(); ++i)
			largest = std::max(largest, std::abs(played[c][i] - plain[c][i]));
		CHECK(largest < 1e-5f);
	}
}

TEST_CASE("the Ambisonics decoder's parameters run up to the Headphones switch", "[unit]")
{
	for (uint32_t id = StripParameter::DecoderFlipLeftRight; id <= StripParameter::DecoderHeadphones; ++id)
	{
		CHECK(isSurroundDecoder(id));
		CHECK(!isObjectModeParameter(id));
	}
	// The Headphones switch keeps id 106 and Object Mode's settings 107 to 109, which automation lanes save.
	CHECK(StripParameter::DecoderHeadphones == 106);
	CHECK(StripParameter::ObjectZones == 107);
	CHECK(StripParameter::SpeakerSnap == 108);
	CHECK(StripParameter::ObjectSize == 109);
	CHECK(!isSurroundDecoder(107));
	CHECK(!isSurroundDecoder(StripParameter::ObjectZones));
	CHECK(!isSurroundDecoder(StripParameter::SpeakerSnap));
	CHECK(!isSurroundDecoder(StripParameter::ObjectSize));
	for (uint32_t id = StripParameter::ObjectZones; id <= StripParameter::ObjectSize; ++id)
	{
		CHECK(isObjectModeParameter(id));
		CHECK(isSurroundPan(id));
	}
}

TEST_CASE("the Ambisonics decoder's parameters are listed where it decodes", "[integration]")
{
	Room room("5.1");
	const Json trackParameters = run(room.client, "parameter.list", {{"channel", room.channel}}).at("parameters");
	const auto names = [](const Json& parameters)
	{
		std::vector<std::string> result;
		for (const Json& parameter : parameters)
			result.push_back(parameter.at("name").get<std::string>());
		return result;
	};
	const std::vector<std::string> decoder = names(trackParameters);
	CHECK(std::count(decoder.begin(), decoder.end(), std::string("Rear-Front Pan")) == 1);
	CHECK(std::count(decoder.begin(), decoder.end(), std::string("Flip L/R")) == 0);
	// The Head-Lock gain's id 113 is the decoder's, like the switch before it: a channel without a decoder has no
	// such setting.
	CHECK(std::count(decoder.begin(), decoder.end(), std::string("Head-Lock")) == 0);

	const ObjectId group = decodedGroup(room);
	const Json groupParameters = run(room.client, "parameter.list", {{"channel", group}}).at("parameters");
	const std::vector<std::string> ambisonics = names(groupParameters);
	CHECK(std::count(ambisonics.begin(), ambisonics.end(), std::string("Rear-Front Pan")) == 0);
	for (const char* expected :
		{"Flip L/R", "Flip F/B", "Flip T/B", "LFE", "Output", "Front Focus", "Off-Focus", "Size", "Follow Head",
			"Azimuth", "Elevation", "Head Tracking", "Yaw", "Pitch", "Roll", "Headphones", "Head-Lock"})
		CHECK(std::count(ambisonics.begin(), ambisonics.end(), std::string(expected)) == 1);
	// The Headphones switch's id is 106, after Head Tracking's 102 to 105.
	bool headphones = false;
	for (const Json& parameter : groupParameters)
		if (parameter.at("name") == "Headphones")
		{
			headphones = true;
			CHECK(parameter.at("target").at("parameter") == 106);
		}
	CHECK(headphones);
}

TEST_CASE("the built-in HRTF set provides binaural filters for every Ambisonics order", "[unit]")
{
	for (int order = 1; order <= 4; ++order)
	{
		const std::shared_ptr<const BinauralFilters> filters = binauralFilters(order, 48000.0);
		REQUIRE(filters != nullptr);
		CHECK(filters->components == static_cast<size_t>((order + 1) * (order + 1)));
		CHECK(filters->taps == 256);
		CHECK(filters->filters.size() == 2 * filters->components * filters->taps);
		const double energy = std::accumulate(filters->filters.begin(), filters->filters.end(), 0.0,
			[](double sum, float value) { return sum + (static_cast<double>(value) * value); });
		CHECK(energy > 1.0);
		CHECK(std::all_of(
			filters->filters.begin(), filters->filters.end(), [](float value) { return std::isfinite(value); }));
	}
	const std::shared_ptr<const BinauralFilters> high = binauralFilters(1, 96000.0);
	REQUIRE(high != nullptr);
	CHECK(high->components == 4);
	CHECK(high->taps == 512);
	CHECK(binauralFilters(0, 48000.0) == nullptr);
	CHECK(binauralFilters(5, 48000.0) == nullptr);
}

TEST_CASE("the built-in HRTF filters keep their response at 44.1, 48 and 96 kHz", "[unit]")
{
	const std::array<double, 9> frequencies = {100.0, 250.0, 500.0, 1000.0, 2000.0, 4000.0, 8000.0, 12000.0, 16000.0};
	const auto magnitude =
		[](const BinauralFilters& filters, double frequency, double rate, size_t ear, size_t component)
	{
		double real = 0.0;
		double imaginary = 0.0;
		const float* values = filters.filters.data() + (((ear * filters.components) + component) * filters.taps);
		for (size_t tap = 0; tap < filters.taps; ++tap)
		{
			const double phase = 2.0 * g_pi * frequency * static_cast<double>(tap) / rate;
			real += static_cast<double>(values[tap]) * std::cos(phase);
			imaginary -= static_cast<double>(values[tap]) * std::sin(phase);
		}
		return std::sqrt((real * real) + (imaginary * imaginary));
	};
	for (int order = 1; order <= 4; ++order)
	{
		const std::shared_ptr<const BinauralFilters> reference = binauralFilters(order, 48000.0);
		REQUIRE(reference != nullptr);
		for (const double rate : {44100.0, 96000.0})
		{
			const std::shared_ptr<const BinauralFilters> filters = binauralFilters(order, rate);
			REQUIRE(filters != nullptr);
			for (const double frequency : frequencies)
			{
				double referencePower = 0.0;
				double power = 0.0;
				for (size_t ear = 0; ear < 2; ++ear)
					for (size_t component = 0; component < reference->components; ++component)
					{
						const double expected = magnitude(*reference, frequency, 48000.0, ear, component);
						const double actual = magnitude(*filters, frequency, rate, ear, component);
						referencePower += expected * expected;
						power += actual * actual;
					}
				const double difference = 10.0 * std::log10(power / referencePower);
				INFO(
					"order " << order << " rate " << rate << " frequency " << frequency << ": " << difference << " dB");
				CHECK(std::abs(difference) < 0.15);
			}
		}
	}
}

TEST_CASE("binaural delay lines are not reused for filters with another number or length", "[unit]")
{
	const std::shared_ptr<const BinauralFilters> longLines = binauralFilters(1, 192000.0);
	const std::shared_ptr<const BinauralFilters> shortLines = binauralFilters(3, 48000.0);
	REQUIRE(longLines != nullptr);
	REQUIRE(shortLines != nullptr);
	REQUIRE(longLines->components * longLines->taps == shortLines->components * shortLines->taps);
	REQUIRE(longLines->components != shortLines->components);
	std::array<float, 25> input{};
	BinauralState state;
	state.components = longLines->components;
	state.taps = longLines->taps;
	state.delay.assign(longLines->components * longLines->taps * 2, 0.0f);
	binauralPush(*longLines, state, input.data());
	input.fill(1.0f);
	binauralPush(*longLines, state, input.data());
	// The lines belong to the first filters: the longer lines' position must not write into the shorter ones, and
	// the convolution reports silence instead of reading them.
	binauralPush(*shortLines, state, input.data());
	CHECK(state.components == longLines->components);
	CHECK(state.taps == longLines->taps);
	float left = 1.0f;
	float right = 1.0f;
	binauralConvolve(*shortLines, state, left, right);
	CHECK(left == 0.0f);
	CHECK(right == 0.0f);
}

TEST_CASE("binaural convolution reports its real-time cost", "[unit][benchmark]")
{
	for (const int order : {1, 4})
		for (const double rate : {48000.0, 96000.0})
		{
			const std::shared_ptr<const BinauralFilters> filters = binauralFilters(order, rate);
			REQUIRE(filters != nullptr);
			BinauralState state;
			state.components = filters->components;
			state.taps = filters->taps;
			state.delay.assign(filters->components * filters->taps * 2, 0.0f);
			std::array<float, 25> input{};
			const auto frames = static_cast<size_t>(rate / 4.0);
			const auto start = std::chrono::steady_clock::now();
			double checksum = 0.0;
			for (size_t frame = 0; frame < frames; ++frame)
			{
				input[frame % filters->components] = static_cast<float>((frame % 97) - 48) * 0.01f;
				binauralPush(*filters, state, input.data());
				float left = 0.0f;
				float right = 0.0f;
				binauralConvolve(*filters, state, left, right);
				checksum += static_cast<double>(left) + static_cast<double>(right);
			}
			const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
			const double realTime = static_cast<double>(frames) / rate;
			std::printf("Binaural convolution %dOA at %.0f Hz: %.1f%% of one core (%.0f ns per frame)\n", order, rate,
				100.0 * seconds / realTime, (seconds * 1e9) / static_cast<double>(frames));
			CHECK(std::isfinite(checksum));
		}
}

TEST_CASE("the Ambisonics decoder's Headphones mode decodes binaurally on a stereo destination", "[integration]")
{
	const auto levels =
		[](const std::string& format, double pan, double front, bool headphones, bool flip, double output)
	{
		Room room("stereo", "mono", 2000.0);
		const ObjectId group = decodedGroup(room, format);
		room.set({{"pan", pan}, {"surround", {{"front", front}}}});
		setDecoder(room, group,
			{{"decoderHeadphones", headphones}, {"decoderFlipLeftRight", flip}, {"decoderOutput", output}});
		run(room.client, "audio.render", {{"frames", 4000}});
		return room.levels(2, 500, g_frames);
	};
	const std::vector<double> left = levels("1OA", -1.0, 0.0, true, false, 0.0);
	const std::vector<double> right = levels("1OA", 1.0, 0.0, true, false, 0.0);
	REQUIRE(left[0] > 0.1);
	CHECK(left[0] > 2.0 * left[1]);
	CHECK(right[1] > 2.0 * right[0]);
	// Flip L/R swaps the ears of a binaural decode, as it mirrors the sound field.
	const std::vector<double> flipped = levels("1OA", -1.0, 0.0, true, true, 0.0);
	CHECK(flipped[0] == Approx(right[0]).margin(5e-3));
	CHECK(flipped[1] == Approx(right[1]).margin(5e-3));
	// Output gain scales the binaural output.
	const std::vector<double> quieter = levels("1OA", -1.0, 0.0, true, false, -6.0206);
	CHECK(quieter[0] == Approx(left[0] * 0.5).margin(5e-3));
	CHECK(quieter[1] == Approx(left[1] * 0.5).margin(5e-3));
	// A source in front is heard equally on both ears, also in fourth order.
	const std::vector<double> front = levels("4OA", 0.0, 1.0, true, false, 0.0);
	CHECK(front[0] == Approx(front[1]).margin(0.06));
	// Speakers mode stays the default, and Headphones mode is a different decode.
	const std::vector<double> speakers = levels("1OA", -1.0, 0.0, false, false, 0.0);
	CHECK(std::abs(left[0] - speakers[0]) > 0.05);
	// On a wider destination the channel decodes to its speakers in either mode.
	Room wide("5.1", "mono", 2000.0);
	const ObjectId group = decodedGroup(wide, "1OA");
	wide.set({{"pan", -1.0}, {"surround", {{"front", 0.0}}}});
	setDecoder(wide, group, {{"decoderHeadphones", true}});
	run(wide.client, "audio.render", {{"frames", 4000}});
	const std::vector<double> decoded = wide.levels(6, 500, g_frames);
	CHECK(decoded[0] > 0.1);
	CHECK(decoded[1] < decoded[0]);
}

TEST_CASE("with Headphones on, the decoder's rotation moves a front source to one ear", "[integration]")
{
	const auto ears = [](const auto& configure)
	{
		Room room("stereo", "mono", 2000.0);
		const ObjectId group = decodedGroup(room, "1OA");
		room.set({{"pan", 0.0}, {"surround", {{"front", 1.0}}}});
		setDecoder(room, group, {{"decoderHeadphones", true}});
		configure(room, group);
		run(room.client, "audio.render", {{"frames", 4000}});
		return room.levels(2, 500, g_frames);
	};
	// Unturned, a source in front is heard on both ears alike.
	const std::vector<double> front = ears([](Room&, ObjectId) {});
	CHECK(front[0] == Approx(front[1]).margin(0.06));
	// A yaw of 90 degrees turns the field before the binaural convolution, so the front source moves to the left ear.
	const std::vector<double> yawed =
		ears([](Room& room, ObjectId group) { setDecoder(room, group, {{"decoderYaw", 90.0}}); });
	CHECK(yawed[0] > 2.0 * yawed[1]);
	// Head tracking turns it the same way with Head Tracking on.
	const std::vector<double> tracked = ears(
		[](Room& room, ObjectId group)
		{
			setDecoder(room, group, {{"decoderHeadTracking", true}});
			run(room.client, "headTracking.set", {{"yaw", 90.0}});
		});
	CHECK(tracked[0] > 2.0 * tracked[1]);
}

TEST_CASE("the Ambisonics decoder's Headphones switch glides without a gap", "[integration]")
{
	Room room("stereo", "mono", 1000.0);
	const ObjectId group = decodedGroup(room, "1OA");
	room.set({{"pan", -0.5}, {"surround", {{"front", 1.0}, {"height", 0.0}}}});
	setDecoder(room, group, {{"decoderHeadphones", false}});
	run(room.client, "transport.play");
	run(room.client, "audio.render", {{"frames", 4092}});
	setDecoder(room, group, {{"decoderHeadphones", true}});
	run(room.client, "audio.render", {{"frames", 600}});
	setDecoder(room, group, {{"decoderHeadphones", false}});
	run(room.client, "audio.render", {{"frames", 600}});
	run(room.client, "transport.stop");
	for (const int output : {2, 3})
	{
		const std::vector<float> samples = room.output(output, 0, 5292);
		double peak = 0.0;
		double most = 0.0;
		for (size_t i = 0; i < samples.size(); ++i)
		{
			peak = std::max(peak, static_cast<double>(std::abs(samples[i])));
			if (i > 0)
				most = std::max(most, static_cast<double>(std::abs(samples[i] - samples[i - 1])));
		}
		const double steepest = peak * (2.0 * g_pi * 1000.0 / 48000.0);
		INFO("output " << output << " peak " << peak << " step " << most);
		CHECK(peak > 0.05);
		CHECK(most < steepest + (peak * 0.02) + 0.01);
		// The binaural line fills while the speakers fade out, so the level doesn't drop to near silence.
		const auto rms = [&](size_t begin, size_t length)
		{
			double sum = 0.0;
			for (size_t i = begin; i < begin + length; ++i)
				sum += static_cast<double>(samples[i]) * samples[i];
			return std::sqrt(sum / static_cast<double>(length));
		};
		const double before = rms(3800, 256);
		double lowest = before;
		for (size_t at = 4092; at + 128 <= 5292; at += 32)
			lowest = std::min(lowest, rms(at, 128));
		INFO("output " << output << " before " << before << " lowest " << lowest);
		CHECK(before > 0.02);
		CHECK(lowest > 0.25 * before);
	}
}

TEST_CASE("changing an Ambisonics channel's order while it plays on Headphones runs cleanly", "[integration]")
{
	Room room("stereo", "mono", 440.0);
	const ObjectId group = decodedGroup(room, "1OA");
	room.set({{"pan", 0.0}, {"surround", {{"front", 1.0}, {"height", 0.0}}}});
	setDecoder(room, group, {{"decoderHeadphones", true}});
	run(room.client, "audio.start");
	for (int step = 0; step < 30; ++step)
	{
		run(room.client, "channel.set", {{"channel", group}, {"format", step % 2 == 0 ? "3OA" : "1OA"}});
		std::this_thread::sleep_for(std::chrono::milliseconds(3));
	}
	run(room.client, "audio.stop");
}

TEST_CASE("a 48 kHz 3OA project after a 192 kHz 1OA one keeps the binaural delay lines in bounds", "[integration]")
{
	Room room("stereo", "mono", 440.0);
	const ObjectId group = decodedGroup(room, "1OA");
	room.set({{"pan", -0.5}, {"surround", {{"front", 1.0}, {"height", 0.0}}}});
	setDecoder(room, group, {{"decoderHeadphones", true}});
	run(room.client, "project.set", {{"sampleRate", 192000.0}});
	const gnubase::test::TempDir dir;
	const std::string longLines = (dir.path() / "long-lines.dawproject").u8string();
	const std::string shortLines = (dir.path() / "short-lines.dawproject").u8string();
	run(room.client, "project.save", {{"path", longLines}});
	run(room.client, "project.set", {{"sampleRate", 48000.0}});
	run(room.client, "channel.set", {{"channel", group}, {"format", "3OA"}});
	run(room.client, "project.save", {{"path", shortLines}});

	// 1OA at 192 kHz and 3OA at 48 kHz take 4 x 1024 and 16 x 256 taps, so their lines have the same total size.
	run(room.client, "project.load", {{"path", longLines}});
	run(room.client, "audio.render", {{"frames", 4096}});
	run(room.client, "project.load", {{"path", shortLines}});
	run(room.client, "audio.render", {{"frames", 4096}});
	for (const int output : {2, 3})
	{
		const std::vector<float> samples = room.output(output, 0, 4096);
		double peak = 0.0;
		for (const float sample : samples)
		{
			REQUIRE(std::isfinite(sample));
			peak = std::max(peak, static_cast<double>(std::abs(sample)));
		}
		INFO("output " << output << " peak " << peak);
		CHECK(peak > 0.01);
	}
}

namespace
{
	// A mono audio track that monitors the room's signal and plays nowhere of its own, so that it only reaches the
	// decoder's side-chain input: the head-locked signal (reference manual pp. 861, 865).
	ObjectId headLockedTrack(Room& room)
	{
		const Json added = run(room.client, "track.add", {{"type", "audio"}, {"format", "mono"}});
		const ObjectId channel = added.at("channel").at("id").get<ObjectId>();
		run(room.client, "channel.set", {{"channel", channel}, {"input", room.in}, {"monitor", true}, {"output", 0}});
		return channel;
	}

	// The bus's levels with the room's track muted and the head-locked signal alone, or the other way round. at is
	// where the next render lands in the dummy device's capture, which the levels are read from.
	std::vector<double> onlyHeadLocked(Room& room, ObjectId locked, bool headLocked, int64_t& at)
	{
		run(room.client, "channel.set", {{"channel", room.channel}, {"mute", headLocked}});
		run(room.client, "channel.set", {{"channel", locked}, {"mute", !headLocked}});
		run(room.client, "transport.locate", {{"position", 0}});
		run(room.client, "transport.play");
		run(room.client, "audio.render", {{"frames", 3000}});
		run(room.client, "transport.stop");
		const std::vector<double> levels = room.levels(6, at + 500, g_frames);
		at += 3000;
		return levels;
	}
} // namespace

TEST_CASE("a head-locked signal through the decoder's side-chain stays unturned", "[integration]")
{
	// Third order, so that a source the yaw turns to the side leaves C nearly silent as it does with the decoder's
	// own yaw: a first-order decode keeps the field's omni component on every speaker.
	Room room("5.1");
	const ObjectId group = decodedGroup(room, "3OA");
	const ObjectId locked = headLockedTrack(room);
	room.set({{"pan", 0.0}, {"surround", {{"front", 1.0}, {"height", 0.0}}}});
	run(room.client, "channel.set", {{"channel", group}, {"decoderSideChain", locked}});
	int64_t at = 0; // where the next render lands in the dummy device's capture

	// The head-locked signal alone: a mono source in the middle, on C, wherever the head turns.
	const std::vector<double> still = onlyHeadLocked(room, locked, true, at);
	REQUIRE(still[2] > 0.6);
	for (const size_t c : {0, 1, 3, 4, 5})
	{
		INFO("channel " << c);
		CHECK(still[c] < 0.02);
	}
	setDecoder(room, group, {{"decoderYaw", 90.0}});
	const std::vector<double> stillTurned = onlyHeadLocked(room, locked, true, at);
	for (size_t c = 0; c < 6; ++c)
	{
		INFO("channel " << c);
		CHECK(stillTurned[c] == Approx(still[c]).margin(2e-3));
	}

	// The decoded sound alone turns with the yaw, as without a side-chain.
	setDecoder(room, group, {{"decoderYaw", 0.0}});
	const std::vector<double> decoded = onlyHeadLocked(room, locked, false, at);
	REQUIRE(decoded[2] > 0.5);
	setDecoder(room, group, {{"decoderYaw", 90.0}});
	const std::vector<double> turned = onlyHeadLocked(room, locked, false, at);
	CHECK(turned[2] < 0.1 * decoded[2]);

	// With both, the turned output keeps the head-locked signal where it was.
	run(room.client, "channel.set", {{"channel", room.channel}, {"mute", false}});
	run(room.client, "channel.set", {{"channel", locked}, {"mute", false}});
	run(room.client, "transport.locate", {{"position", 0}});
	run(room.client, "transport.play");
	run(room.client, "audio.render", {{"frames", 3000}});
	run(room.client, "transport.stop");
	const std::vector<double> both = room.levels(6, at + 500, g_frames);
	CHECK(both[2] > 0.6);
	CHECK(both[2] > turned[2]);
}

TEST_CASE("the Head-Lock gain scales the decoder's head-locked signal", "[integration]")
{
	Room room("5.1");
	const ObjectId group = decodedGroup(room);
	const ObjectId locked = headLockedTrack(room);
	room.set({{"pan", 0.0}, {"surround", {{"front", 1.0}, {"height", 0.0}}}});
	run(room.client, "channel.set", {{"channel", group}, {"decoderSideChain", locked}});
	int64_t at = 0; // where the next render lands in the dummy device's capture
	const std::vector<double> full = onlyHeadLocked(room, locked, true, at);
	REQUIRE(full[2] > 0.6);
	setDecoder(room, group, {{"decoderHeadLock", 50.0}});
	const std::vector<double> half = onlyHeadLocked(room, locked, true, at);
	CHECK(half[2] == Approx(0.5 * full[2]).margin(2e-3));
	setDecoder(room, group, {{"decoderHeadLock", 0.0}});
	const std::vector<double> silent = onlyHeadLocked(room, locked, true, at);
	for (size_t c = 0; c < 6; ++c)
	{
		INFO("channel " << c);
		CHECK(silent[c] < 0.01);
	}
	// Without a source, no gain adds anything.
	run(room.client, "channel.set", {{"channel", group}, {"decoderSideChain", 0}});
	setDecoder(room, group, {{"decoderHeadLock", 100.0}});
	const std::vector<double> none = onlyHeadLocked(room, locked, true, at);
	for (size_t c = 0; c < 6; ++c)
	{
		INFO("channel " << c);
		CHECK(none[c] < 0.01);
	}
}

TEST_CASE("the head-locked signal plays through an insert before the decoder's fader", "[integration]")
{
	// A slot before the fader gives the channel a source node of its own, while the decoder runs in the fader's part
	// of the channel (pp. 861, 865): the head-locked signal must reach it there, in the decoder's output format.
	Room room("5.1");
	const ObjectId group = decodedGroup(room);
	const ObjectId locked = headLockedTrack(room);
	room.set({{"pan", 0.0}, {"surround", {{"front", 1.0}, {"height", 0.0}}}});
	run(room.client, "channel.set", {{"channel", group}, {"decoderSideChain", locked}});
	const Json slot =
		run(room.client, "plugin.insert", {{"channel", group}, {"plugin", "builtin:gainPan"}}).at("slot").at("id");
	gnubase::test::waitForPlugin(room.client, slot);
	run(room.client, "channel.set", {{"channel", group}, {"preFaderSlots", 1}});

	// The head-locked signal alone, a mono source in the middle: on C, as without the insert.
	int64_t at = 0;
	const std::vector<double> levels = onlyHeadLocked(room, locked, true, at);
	REQUIRE(levels[2] > 0.6);
	for (const size_t c : {0, 1, 3, 4, 5})
	{
		INFO("channel " << c);
		CHECK(levels[c] < 0.02);
	}
}

TEST_CASE("a solo keeps the head-locked signal and its channel heard together", "[integration]")
{
	// The source plays into the channel that decodes, so a solo of either hears the other (rendersnapshot): the
	// head-locked signal stays on C, while the room's source, hard left, decodes to the side.
	Room room("5.1");
	const ObjectId group = decodedGroup(room);
	const ObjectId locked = headLockedTrack(room);
	room.set({{"pan", -1.0}, {"surround", {{"front", 1.0}, {"height", 0.0}}}});
	run(room.client, "channel.set", {{"channel", group}, {"decoderSideChain", locked}});
	int64_t at = 0;
	const auto levels = [&room, &at]
	{
		run(room.client, "transport.locate", {{"position", 0}});
		run(room.client, "transport.play");
		run(room.client, "audio.render", {{"frames", 3000}});
		run(room.client, "transport.stop");
		const std::vector<double> result = room.levels(6, at + 500, g_frames);
		at += 3000;
		return result;
	};

	// The channel that decodes is soloed: the whole mix is heard, the music that plays into it and the head-locked
	// signal of its side-chain.
	run(room.client, "channel.set", {{"channel", group}, {"solo", true}});
	const std::vector<double> music = levels();
	CHECK(music[2] > 0.6);
	CHECK(std::max(music[0], music[4]) > 0.3);

	// A track that plays into it is soloed: the music is heard.
	run(room.client, "channel.set", {{"channel", group}, {"solo", false}});
	run(room.client, "channel.set", {{"channel", room.channel}, {"solo", true}});
	const std::vector<double> track = levels();
	CHECK(std::max(track[0], track[4]) > 0.3);

	// The head-locked signal's source is soloed: the channel it plays into is heard with it, so the signal comes
	// through, and no other track does.
	run(room.client, "channel.set", {{"channel", room.channel}, {"solo", false}});
	run(room.client, "channel.set", {{"channel", locked}, {"solo", true}});
	const std::vector<double> soloed = levels();
	CHECK(soloed[2] > 0.6);
	for (const size_t c : {0, 1, 3, 4, 5})
	{
		INFO("channel " << c);
		CHECK(soloed[c] < 0.02);
	}
}

TEST_CASE("removing the head-locked signal's source takes it away, undone", "[integration]")
{
	Room room("5.1");
	const ObjectId group = decodedGroup(room);
	const ObjectId locked = headLockedTrack(room);
	run(room.client, "channel.set", {{"channel", group}, {"decoderSideChain", locked}});
	const auto source = [&room, group]
	{
		const Json project = run(room.client, "project.get");
		for (const Json& channel : project.at("channels"))
			if (channel.at("id") == group)
				return channel.at("decoderSideChain").get<ObjectId>();
		return ObjectId{0};
	};
	REQUIRE(source() == locked);
	ObjectId track = 0;
	const Json project = run(room.client, "project.get");
	for (const Json& each : project.at("tracks"))
		if (each.at("channel") == locked)
			track = each.at("id").get<ObjectId>();
	REQUIRE(track != 0);

	// The source's track goes: so does the channel's side-chain connection to it.
	run(room.client, "track.remove", {{"track", track}});
	CHECK(source() == 0);
	run(room.client, "history.undo");
	CHECK(source() == locked);
}

TEST_CASE("a channel that stops decoding keeps no head-locked source", "[integration]")
{
	Room room("5.1");
	const ObjectId group = decodedGroup(room);
	const ObjectId locked = headLockedTrack(room);
	run(room.client, "channel.set", {{"channel", group}, {"decoderSideChain", locked}});

	// A 5.1 channel decodes nothing, so its head-locked source goes: a connection nobody sees must not count in
	// the routing, nor come back with the project.
	run(room.client, "channel.set", {{"channel", group}, {"format", "5.1"}});
	const Json changed = run(room.client, "project.get");
	for (const Json& channel : changed.at("channels"))
		if (channel.at("id") == group)
			CHECK(channel.at("decoderSideChain") == 0);
	const gnubase::test::TempDir dir;
	const std::string file = (dir.path() / "decoded.dawproject").u8string();
	run(room.client, "project.save", {{"path", file}});
	run(room.client, "project.new");
	run(room.client, "project.load", {{"path", file}});
	CHECK(run(room.client, "project.get") == changed);
}

TEST_CASE("the Field Size of an Ambisonics panner plays its sources farther away and quieter", "[unit]")
{
	// Id 114 is the panner's own, past the head-locked signal's gain 113, and it is the surround panner's, not the
	// decoder's: an Ambisonics panner encodes with it wherever it plays (p. 857).
	CHECK(StripParameter::FieldSize == 114);
	CHECK(isSurroundPan(StripParameter::FieldSize));
	CHECK_FALSE(isSurroundDecoder(StripParameter::FieldSize));
	CHECK(pannerHasParameter(Panner::Surround, StripParameter::FieldSize));
	CHECK_FALSE(pannerHasParameter(Panner::Decoder, StripParameter::FieldSize));
	const processors::ParameterInfo* info = findStripParameter(StripParameter::FieldSize);
	REQUIRE(info != nullptr);
	CHECK(info->name == "Field Size");
	CHECK(info->minimum == Approx(0.0));
	CHECK(info->maximum == Approx(100.0));
	CHECK(info->defaultValue == Approx(100.0));
	CHECK(info->unit == "%");
	// A field of 100 % is the room's radius away, and shrinks to half of it: twice the distance, half the level.
	SurroundPan settings = {};
	CHECK(settings.fieldSize == Approx(100.0));
	CHECK(pannerFieldDistance(settings) == Approx(g_pannerRoomRadius));
	settings.fieldSize = 50.0;
	CHECK(pannerFieldDistance(settings) == Approx(2.0 * g_pannerRoomRadius));
	settings.fieldSize = 0.0;
	CHECK(pannerFieldDistance(settings) == Approx(100.0 * g_pannerRoomRadius));

	// Every component of the encoded source follows the level the distance leaves: half at half the field, and
	// none at a field of no size.
	const SurroundPan full = {};
	SurroundGains plain{};
	surroundGains(ChannelFormat::Ambisonics3, 1, 0.6, full, plain);
	settings = full;
	settings.fieldSize = 50.0;
	SurroundGains half{};
	surroundGains(ChannelFormat::Ambisonics3, 1, 0.6, settings, half);
	for (size_t c = 0; c < plain[0].size(); ++c)
		CHECK(half[0][c] == Approx(plain[0][c] / 2.0f).margin(1e-6));
	settings.fieldSize = 0.0;
	SurroundGains none{};
	surroundGains(ChannelFormat::Ambisonics3, 1, 0.6, settings, none);
	for (const double gain : none[0])
		CHECK(gain == Approx(0.0));
	// A speaker destination has no sound field to size: its gains stay what the panner's other settings make them.
	SurroundPan surround = full;
	surround.fieldSize = 25.0;
	CHECK(panned(ChannelFormat::Surround51, 0.0, surround) == panned(ChannelFormat::Surround51, 0.0, full));
}

TEST_CASE("the Head-Lock gain is the decoder's own strip parameter", "[unit]")
{
	// Id 113 belongs to the decoder's settings, past the Object Mode's last one (ObjectSize) and past the ids the
	// strip's side-chain switches take (110 to 112): no channel has it without a decoder, and the strip's tools start
	// past it.
	CHECK(isSurroundPan(StripParameter::DecoderHeadLock));
	CHECK(isSurroundDecoder(StripParameter::DecoderHeadLock));
	CHECK(pannerHasParameter(Panner::Decoder, StripParameter::DecoderHeadLock));
	CHECK_FALSE(pannerHasParameter(Panner::Surround, StripParameter::DecoderHeadLock));
	CHECK_FALSE(pannerHasParameter(Panner::None, StripParameter::DecoderHeadLock));
	CHECK_FALSE(isSurroundPan(110));
	CHECK_FALSE(isSurroundPan(StripParameter::ToolsOn));
	CHECK(isObjectModeParameter(StripParameter::ObjectSize));
	CHECK_FALSE(isObjectModeParameter(StripParameter::DecoderHeadLock));
}

TEST_CASE("a decoder side-chain source is a channel that doesn't make a loop", "[integration]")
{
	Room room("5.1");
	const ObjectId group = decodedGroup(room);
	const ObjectId locked = headLockedTrack(room);

	// A channel that decodes takes a source; a stereo one doesn't decode.
	CHECK_THAT(reject(room.client, "channel.set", {{"channel", locked}, {"decoderSideChain", group}}),
		ContainsSubstring("Ambisonics channel"));
	CHECK_THAT(reject(room.client, "channel.set", {{"channel", group}, {"decoderSideChain", 999999}}),
		ContainsSubstring("no channel"));
	CHECK_THAT(reject(room.client, "channel.set", {{"channel", group}, {"decoderSideChain", group}}),
		ContainsSubstring("no channel"));
	// A MIDI channel has no audio to send, whichever channel decodes.
	const ObjectId midi = run(room.client, "track.add", {{"type", "midi"}}).at("channel").at("id").get<ObjectId>();
	CHECK_THAT(reject(room.client, "channel.set", {{"channel", group}, {"decoderSideChain", midi}}),
		ContainsSubstring("has no audio"));

	// A source whose audio comes from the channel that decodes would make a loop.
	const Json inner = run(room.client, "track.add", {{"type", "group"}, {"format", "1OA"}}).at("channel");
	const ObjectId second = inner.at("id").get<ObjectId>();
	run(room.client, "channel.set", {{"channel", second}, {"output", room.bus}});
	const ObjectId first =
		run(room.client, "track.add", {{"type", "group"}, {"format", "1OA"}}).at("channel").at("id").get<ObjectId>();
	run(room.client, "channel.set", {{"channel", first}, {"output", second}});
	CHECK_THAT(reject(room.client, "channel.set", {{"channel", first}, {"decoderSideChain", second}}),
		ContainsSubstring("loop"));
	// The other way round is no loop: the source plays nowhere the channel goes.
	run(room.client, "channel.set", {{"channel", second}, {"decoderSideChain", first}});
	CHECK(run(room.client, "channel.set", {{"channel", second}, {"decoderSideChain", 0}})
			  .at("channel")
			  .at("decoderSideChain") == 0);
}

TEST_CASE("the decoder's side-chain source and Head-Lock are undone and saved", "[integration]")
{
	Room room("5.1");
	const ObjectId group = decodedGroup(room);
	const ObjectId locked = headLockedTrack(room);
	run(room.client, "channel.set",
		{{"channel", group}, {"decoderSideChain", locked}, {"surround", {{"decoderHeadLock", 60.0}}}});
	const auto groupJson = [&]
	{
		const Json project = run(room.client, "project.get");
		for (const Json& channel : project.at("channels"))
			if (channel.at("id") == group)
				return channel;
		return Json();
	};
	const Json changed = groupJson();
	CHECK(changed.at("decoderSideChain") == locked);
	CHECK(changed.at("surround").at("decoderHeadLock") == 60.0);
	run(room.client, "history.undo");
	const Json undone = groupJson();
	CHECK(undone.at("decoderSideChain") == 0);
	CHECK(undone.at("surround").at("decoderHeadLock") == 100.0);
	run(room.client, "history.redo");
	CHECK(groupJson() == changed);

	// A saved project keeps them, also where the source plays nowhere of its own.
	const gnubase::test::TempDir dir;
	const std::string file = (dir.path() / "headlocked.dawproject").u8string();
	const Json project = run(room.client, "project.get");
	run(room.client, "project.save", {{"path", file}});
	run(room.client, "project.new");
	run(room.client, "project.load", {{"path", file}});
	CHECK(run(room.client, "project.get") == project);
}

TEST_CASE("a Head-Lock change while the decoder plays glides", "[integration]")
{
	Room room("5.1", "mono", 1000.0);
	const ObjectId group = decodedGroup(room);
	const ObjectId locked = headLockedTrack(room);
	room.set({{"pan", 0.0}, {"surround", {{"front", 1.0}, {"height", 0.0}}}});
	run(room.client, "channel.set", {{"channel", group}, {"decoderSideChain", locked}});
	run(room.client, "channel.set", {{"channel", room.channel}, {"mute", true}});
	run(room.client, "transport.play");
	run(room.client, "audio.render", {{"frames", 4092}}); // the 1 kHz sine at a peak
	setDecoder(room, group, {{"decoderHeadLock", 0.0}});
	run(room.client, "audio.render", {{"frames", 600}});
	run(room.client, "transport.stop");
	// The head-locked signal of a mono source in the middle is on C, the bus's third channel.
	const std::vector<float> samples = room.output(4, 0, 4692);
	double peak = 0.0;
	double most = 0.0;
	for (size_t i = 0; i < samples.size(); ++i)
	{
		peak = std::max(peak, static_cast<double>(std::abs(samples[i])));
		if (i > 0)
			most = std::max(most, static_cast<double>(std::abs(samples[i] - samples[i - 1])));
	}
	INFO("peak " << peak << " step " << most);
	// It fades out over the ramp instead of jumping to silence: no step beyond the sine's own steepest one.
	CHECK(peak > 0.05);
	CHECK(most < (peak * (2.0 * g_pi * 1000.0 / 48000.0)) + (peak * 0.02) + 0.01);
	// And it ends silent.
	const std::vector<float> end = room.output(4, 4692 - 200, 200);
	double last = 0.0;
	for (const float sample : end)
		last = std::max(last, static_cast<double>(std::abs(sample)));
	CHECK(last < 0.01);
}

TEST_CASE("the Ambisonics decoder's settings are undone and saved", "[integration]")
{
	Room room("5.1");
	const ObjectId group = decodedGroup(room);
	setDecoder(room, group,
		{{"decoderFlipLeftRight", true}, {"decoderOutput", -3.0}, {"decoderFrontFocus", true},
			{"decoderHeadTracking", true}, {"decoderYaw", 40.0}, {"decoderHeadphones", true}});
	const auto groupJson = [&]
	{
		const Json project = run(room.client, "project.get");
		for (const Json& channel : project.at("channels"))
			if (channel.at("id") == group)
				return channel;
		return Json();
	};
	const Json changed = groupJson();
	CHECK(changed.at("surround").at("decoderFlipLeftRight") == true);
	CHECK(changed.at("surround").at("decoderOutput") == -3.0);
	CHECK(changed.at("surround").at("decoderFrontFocus") == true);
	CHECK(changed.at("surround").at("decoderHeadTracking") == true);
	CHECK(changed.at("surround").at("decoderYaw") == 40.0);
	CHECK(changed.at("surround").at("decoderHeadphones") == true);
	run(room.client, "history.undo");
	const Json undone = groupJson();
	CHECK(undone.at("surround").at("decoderFlipLeftRight") == false);
	CHECK(undone.at("surround").at("decoderOutput") == 0.0);
	CHECK(undone.at("surround").at("decoderFrontFocus") == false);
	CHECK(undone.at("surround").at("decoderHeadTracking") == false);
	CHECK(undone.at("surround").at("decoderYaw") == 0.0);
	CHECK(undone.at("surround").at("decoderHeadphones") == false);
	run(room.client, "history.redo");
	CHECK(groupJson() == changed);

	const gnubase::test::TempDir dir;
	const std::string file = (dir.path() / "decoder.dawproject").u8string();
	const Json project = run(room.client, "project.get");
	run(room.client, "project.save", {{"path", file}});
	run(room.client, "project.new");
	run(room.client, "project.load", {{"path", file}});
	CHECK(run(room.client, "project.get") == project);
}

TEST_CASE("the head tracking direction is the room direction the listener faces", "[unit]")
{
	const auto encode = [](const RoomPosition& at)
	{
		SurroundPan settings;
		settings.front = at.y;
		settings.height = at.z;
		SurroundGains gains{};
		surroundGains(ChannelFormat::Ambisonics3, 1, at.x, settings, gains);
		return gains[0];
	};
	const std::array<float, g_maxFormatSpeakers> front = encode(RoomPosition{0.0, 1.0, 0.0});
	RoomPosition at = ambisonicsHeadDirection(0.0, 0.0, 0.0);
	CHECK(at.x == Approx(0.0).margin(1e-9));
	CHECK(at.y == Approx(1.0).margin(1e-9));
	CHECK(at.z == Approx(0.0).margin(1e-9));
	at = ambisonicsHeadDirection(90.0, 0.0, 0.0);
	CHECK(at.x == Approx(1.0).margin(1e-9));
	at = ambisonicsHeadDirection(0.0, 90.0, 0.0);
	CHECK(at.z == Approx(1.0).margin(1e-9));

	// Turning the head brings the direction it faces to the front, for any yaw, pitch and roll.
	constexpr std::array<std::array<double, 3>, 4> angles = {
		{{35.0, 0.0, 0.0}, {0.0, -40.0, 0.0}, {0.0, 0.0, 25.0}, {-20.0, 15.0, -10.0}}};
	for (const auto& angle : angles)
	{
		const RoomPosition facing = ambisonicsHeadDirection(angle[0], angle[1], angle[2]);
		const double reach = std::max({std::abs(facing.x), std::abs(facing.y), std::abs(facing.z)});
		const std::array<float, g_maxFormatSpeakers> encoded =
			encode(RoomPosition{facing.x / reach, facing.y / reach, facing.z / reach});
		const RotationGains gains = ambisonicsRotation(angle[0], angle[1], angle[2]);
		for (size_t to = 0; to < front.size(); ++to)
		{
			double sum = 0.0;
			for (size_t from = 0; from < encoded.size(); ++from)
				sum += static_cast<double>(gains[to][from]) * encoded[from];
			INFO("turn " << angle[0] << ", " << angle[1] << ", " << angle[2] << " ACN " << to);
			CHECK(sum == Approx(front[to]).margin(1e-5));
		}
	}
}

TEST_CASE("the Ambisonics decoder turns the sound field by its yaw, pitch and roll", "[integration]")
{
	const auto render = [](double pan, double front, double height, double yaw, double pitch, double roll)
	{
		Room room("7.1.4");
		const ObjectId group = decodedGroup(room);
		room.set({{"pan", pan}, {"surround", {{"front", front}, {"height", height}}}});
		setDecoder(room, group, {{"decoderYaw", yaw}, {"decoderPitch", pitch}, {"decoderRoll", roll}});
		run(room.client, "audio.render", {{"frames", 3000}});
		return room.levels(12, 500, g_frames);
	};
	// What is at the right is in front once the sound field turned the other way; what is above is in front when the
	// field turned down, and on the left when it rolled.
	const std::vector<double> right = render(1.0, 0.0, 0.0, 0.0, 0.0, 0.0);
	const std::vector<double> rightToFront = render(1.0, 0.0, 0.0, 90.0, 0.0, 0.0);
	const std::vector<double> front = render(0.0, 1.0, 0.0, 0.0, 0.0, 0.0);
	CHECK(std::accumulate(right.begin(), right.end(), 0.0) > 0.5);
	checkLevels(rightToFront, front);

	const std::vector<double> above = render(0.0, 0.0, 1.0, 0.0, 0.0, 0.0);
	const std::vector<double> aboveToFront = render(0.0, 0.0, 1.0, 0.0, 90.0, 0.0);
	CHECK(std::accumulate(above.begin(), above.end(), 0.0) > 0.5);
	checkLevels(aboveToFront, front);
	const std::vector<double> aboveToLeft = render(0.0, 0.0, 1.0, 0.0, 0.0, 90.0);
	const std::vector<double> left = render(-1.0, 0.0, 0.0, 0.0, 0.0, 0.0);
	checkLevels(aboveToLeft, left);
}

TEST_CASE("head tracking turns the decoder's sound field and Follow Head turns its sector with it", "[integration]")
{
	{
		const auto render = [](double pan, double front, bool headTracking, double yaw)
		{
			Room room("5.1");
			const ObjectId group = decodedGroup(room);
			room.set({{"pan", pan}, {"surround", {{"front", front}, {"height", 0.0}}}});
			setDecoder(room, group, {{"decoderHeadTracking", headTracking}});
			if (headTracking)
				run(room.client, "headTracking.set", {{"yaw", yaw}});
			run(room.client, "audio.render", {{"frames", 3000}});
			return room.levels(6, 500, g_frames);
		};
		const std::vector<double> reference = render(0.0, 1.0, false, 0.0);
		const std::vector<double> turned = render(1.0, 0.0, true, 90.0);
		checkLevels(turned, reference);
		// Reset turns the field back: the source at the right is heard on the side again.
		Room room("5.1");
		const ObjectId group = decodedGroup(room);
		room.set({{"pan", 1.0}, {"surround", {{"front", 0.0}, {"height", 0.0}}}});
		setDecoder(room, group, {{"decoderHeadTracking", true}});
		run(room.client, "headTracking.set", {{"yaw", 90.0}});
		run(room.client, "audio.render", {{"frames", 3000}});
		run(room.client, "headTracking.reset");
		run(room.client, "audio.render", {{"frames", 3000}});
		const std::vector<double> reset = room.levels(6, 3500, g_frames);
		checkLevels(reset, render(1.0, 0.0, false, 0.0));
	}

	// Follow Head points the Focus sector where the listener looks: right, when the head is turned there.
	const auto focused = [](bool followHead)
	{
		Room room("5.1");
		const ObjectId group = decodedGroup(room, "4OA");
		room.set({{"pan", 1.0}, {"surround", {{"front", 0.0}, {"height", 0.0}}}});
		setDecoder(room, group,
			{{"decoderHeadTracking", true}, {"decoderFrontFocus", true}, {"decoderOffFocus", -60.0},
				{"decoderSize", 20.0}, {"decoderFollowHead", followHead}});
		run(room.client, "headTracking.set", {{"yaw", 90.0}});
		run(room.client, "audio.render", {{"frames", 3000}});
		const std::vector<double> levels = room.levels(6, 500, g_frames);
		return std::accumulate(levels.begin(), levels.end(), 0.0);
	};
	const double withFollow = focused(true);
	const double withoutFollow = focused(false);
	INFO("with " << withFollow << " without " << withoutFollow);
	CHECK(withFollow > 3.0 * withoutFollow);
}

TEST_CASE("the first decoder turn glides from no rotation, not from silence", "[integration]")
{
	const auto early = [](double yaw)
	{
		Room room("5.1");
		const ObjectId group = decodedGroup(room);
		room.set({{"pan", 1.0}, {"surround", {{"front", 0.0}, {"height", 0.0}}}});
		setDecoder(room, group, {{"decoderHeadTracking", true}});
		run(room.client, "headTracking.set", {{"yaw", yaw}});
		run(room.client, "audio.render", {{"frames", 3000}});
		double sum = 0.0;
		size_t count = 0;
		for (int c = 0; c < 6; ++c)
		{
			const std::vector<float> samples = room.output(2 + c, 0, 64);
			for (const float sample : samples)
			{
				sum += static_cast<double>(sample) * sample;
				++count;
			}
		}
		return std::sqrt(sum / static_cast<double>(count));
	};
	const double unturned = early(0.0);
	const double turned = early(90.0);
	INFO("unturned " << unturned << " turned " << turned);
	CHECK(unturned > 0.05);
	CHECK(turned > 0.8 * unturned);
}

TEST_CASE("a decoder yaw change while playing glides", "[integration]")
{
	const auto steps = [](Room& room, int8_t output, const auto& change)
	{
		run(room.client, "transport.play");
		run(room.client, "audio.render", {{"frames", 4092}}); // the 1 kHz sine at a peak
		change();
		run(room.client, "audio.render", {{"frames", 600}});
		run(room.client, "transport.stop");
		const std::vector<float> samples = room.output(output, 0, 4692);
		double peak = 0.0;
		double most = 0.0;
		for (size_t i = 0; i < samples.size(); ++i)
		{
			peak = std::max(peak, static_cast<double>(std::abs(samples[i])));
			if (i > 0)
				most = std::max(most, static_cast<double>(std::abs(samples[i] - samples[i - 1])));
		}
		INFO("peak " << peak << " step " << most);
		const double steepest = peak * (2.0 * g_pi * 1000.0 / 48000.0);
		CHECK(peak > 0.05);
		CHECK(most < steepest + (peak * 0.02) + 0.01);
	};
	{
		Room room("5.1", "mono", 1000.0);
		const ObjectId group = decodedGroup(room);
		room.set({{"pan", 0.0}, {"surround", {{"front", 1.0}, {"height", 0.0}}}});
		steps(room, 4, [&] { setDecoder(room, group, {{"decoderYaw", 90.0}}); });
	}
	{
		Room room("5.1", "mono", 1000.0);
		const ObjectId group = decodedGroup(room);
		room.set({{"pan", 0.0}, {"surround", {{"front", 1.0}, {"height", 0.0}}}});
		setDecoder(room, group, {{"decoderHeadTracking", true}});
		steps(room, 4, [&] { run(room.client, "headTracking.set", {{"yaw", 90.0}}); });
	}
	{
		Room room("5.1", "mono", 1000.0);
		const ObjectId group = decodedGroup(room);
		room.set({{"pan", 0.0}, {"surround", {{"front", 1.0}, {"height", 0.0}}}});
		setDecoder(room, group,
			{{"decoderHeadTracking", true}, {"decoderFrontFocus", true}, {"decoderOffFocus", -24.0},
				{"decoderSize", 30.0}, {"decoderFollowHead", true}});
		steps(room, 4, [&] { run(room.client, "headTracking.set", {{"yaw", 90.0}}); });
	}
}

namespace
{
	// A small SOFA file that tools/hrtf/make_test_sofa.py writes from made-up measurements, at 48 or 44.1 kHz.
	std::string sofaFile(const char* name)
	{
		return (std::filesystem::path(GNUBASE_TEST_DATA_DIR) / "hrtf" / name).u8string();
	}

	// A stereo room whose 1OA group the decoder decodes binaurally, for a source at pan.
	class SofaRoom
	{
	public:
		explicit SofaRoom(double pan) : room("stereo", "mono", 2000.0)
		{
			group = decodedGroup(room, "1OA");
			room.set({{"pan", pan}, {"surround", {{"front", 0.0}}}});
			setDecoder(room, group, {{"decoderHeadphones", true}});
		}

		// hrtf.set, which chooses the decoder's head-related transfer functions.
		Json set(Json parameters) { return run(room.client, "hrtf.set", std::move(parameters)); }

		// The level of the left and the right ear of a render.
		std::vector<double> ears()
		{
			run(room.client, "audio.render", {{"frames", 4000}});
			return room.levels(2, 500, g_frames);
		}

		// Both ears' samples of a render, one after the other.
		std::vector<float> samples()
		{
			run(room.client, "audio.render", {{"frames", 4000}});
			std::vector<float> both = room.output(2, 0, 4000);
			const std::vector<float> right = room.output(3, 0, 4000);
			both.insert(both.end(), right.begin(), right.end());
			return both;
		}

		Room room;
		ObjectId group = 0;
	};

	// The bytes of a file.
	std::string bytes(const std::filesystem::path& file)
	{
		std::ifstream stream(file, std::ios::binary);
		return std::string((std::istreambuf_iterator<char>(stream)), std::istreambuf_iterator<char>());
	}

	void writeBytes(const std::filesystem::path& file, const std::string& data)
	{
		std::ofstream stream(file, std::ios::binary);
		stream.write(data.data(), static_cast<std::streamsize>(data.size()));
	}
}

TEST_CASE("a SOFA file gives the decoder its own head-related transfer functions", "[integration]")
{
	// The file's responses arrive at the ear on the side of a source first and loudest, so a source hard left is
	// louder in the left ear and one hard right in the right ear.
	{
		SofaRoom room(-1.0);
		const Json state = room.set({{"mode", "file"}, {"file", sofaFile("decoder-48000hz.sofa")}});
		CHECK(state.at("mode") == "file");
		CHECK(state.at("file") == sofaFile("decoder-48000hz.sofa"));
		CHECK(state.at("available") == true);
		CHECK(state.at("error").get<std::string>().empty());
		CHECK(run(room.room.client, "hrtf.get").at("available") == true);
		const std::vector<double> ears = room.ears();
		REQUIRE(ears[0] > 0.01);
		CHECK(ears[0] > 1.5 * ears[1]);
	}
	{
		SofaRoom room(1.0);
		REQUIRE(room.set({{"mode", "file"}, {"file", sofaFile("decoder-48000hz.sofa")}}).at("available") == true);
		const std::vector<double> ears = room.ears();
		REQUIRE(ears[1] > 0.01);
		CHECK(ears[1] > 1.5 * ears[0]);
	}
	// The file's measurements are the decoder's own: they don't decode like the built-in set does.
	{
		SofaRoom room(-1.0);
		const std::vector<double> builtIn = room.ears();
		REQUIRE(room.set({{"file", sofaFile("decoder-48000hz.sofa")}}).at("available") == true);
		CHECK(room.set({{"mode", "file"}}).at("available") == true);
		const std::vector<double> file = room.ears();
		CHECK(file[0] != Approx(builtIn[0]).margin(1e-3));
	}
}

TEST_CASE("a SOFA file at another sample rate is resampled to the project's", "[integration]")
{
	// The project plays at 48 kHz and the file measures at 44.1: its responses are resampled, and the ears still
	// separate a source on their side.
	SofaRoom left(-1.0);
	REQUIRE(left.set({{"mode", "file"}, {"file", sofaFile("decoder-44100hz.sofa")}}).at("available") == true);
	const std::vector<double> ears = left.ears();
	REQUIRE(ears[0] > 0.01);
	CHECK(ears[0] > 1.5 * ears[1]);
	SofaRoom right(1.0);
	REQUIRE(right.set({{"mode", "file"}, {"file", sofaFile("decoder-44100hz.sofa")}}).at("available") == true);
	const std::vector<double> other = right.ears();
	REQUIRE(other[1] > 0.01);
	CHECK(other[1] > 1.5 * other[0]);
}

TEST_CASE("File mode plays the built-in transfer functions when the file cannot be read", "[integration]")
{
	const gnubase::test::TempDir dir;
	SofaRoom room(-1.0);
	const std::vector<float> builtIn = room.samples();
	REQUIRE(!builtIn.empty());
	// No file yet: File mode says so and the built-in set plays, bit for bit the same.
	const Json noFile = room.set({{"mode", "file"}});
	CHECK(noFile.at("mode") == "file");
	CHECK(noFile.at("available") == false);
	CHECK_THAT(noFile.at("error").get<std::string>(), ContainsSubstring("no SOFA file"));
	CHECK(room.samples() == builtIn);
	// A path that leads nowhere.
	const Json missing = room.set({{"file", (dir.path() / "nothing.sofa").u8string()}});
	CHECK(missing.at("available") == false);
	CHECK(!missing.at("error").get<std::string>().empty());
	CHECK(room.samples() == builtIn);
	// A file that is not a SOFA file at all.
	const std::filesystem::path broken = dir.path() / "broken.sofa";
	writeBytes(broken, std::string(4096, 'Z'));
	const Json refused = room.set({{"file", broken.u8string()}});
	CHECK(refused.at("available") == false);
	CHECK_THAT(refused.at("error").get<std::string>(), ContainsSubstring("not a SOFA file"));
	CHECK(room.samples() == builtIn);
	// A truncated file: the first half of one that works.
	const std::string whole = bytes(sofaFile("decoder-48000hz.sofa"));
	REQUIRE(whole.size() > 4096);
	const std::filesystem::path truncated = dir.path() / "truncated.sofa";
	writeBytes(truncated, whole.substr(0, whole.size() / 2));
	const Json cut = room.set({{"file", truncated.u8string()}});
	CHECK(cut.at("available") == false);
	CHECK(!cut.at("error").get<std::string>().empty());
	CHECK(room.samples() == builtIn);
	// The whole file plays, and sounds like the file rather than like the built-in set.
	CHECK(room.set({{"file", sofaFile("decoder-48000hz.sofa")}}).at("available") == true);
	const std::vector<float> file = room.samples();
	REQUIRE(file.size() == builtIn.size());
	CHECK(file != builtIn);
}

TEST_CASE("the decoder's SOFA filters render bit-identically with any number of processing threads", "[integration]")
{
	const auto render = [](int threads)
	{
		SofaRoom room(-1.0);
		run(room.room.client, "audio.setProcessing", {{"threads", threads}});
		REQUIRE(room.set({{"mode", "file"}, {"file", sofaFile("decoder-48000hz.sofa")}}).at("available") == true);
		return room.samples();
	};
	const std::vector<float> one = render(1);
	REQUIRE(!one.empty());
	bool sound = false;
	for (const float sample : one)
		sound = sound || sample != 0.0f;
	REQUIRE(sound);
	for (const int threads : {2, 4})
	{
		CAPTURE(threads);
		const std::vector<float> many = render(threads);
		REQUIRE(many.size() == one.size());
		CHECK(std::memcmp(many.data(), one.data(), one.size() * sizeof(float)) == 0);
	}
}

TEST_CASE("another set of head-related transfer functions crossfades while the decoder plays", "[integration]")
{
	// The two files measure the same way, so their filters have the same components and taps and the decoder's delay
	// lines serve both: the set that takes over fades in over 5 ms, as the Headphones switch does, and neither ear
	// steps at a block's edge.
	SofaRoom room(-1.0);
	REQUIRE(room.set({{"mode", "file"}, {"file", sofaFile("decoder-48000hz.sofa")}}).at("available") == true);
	run(room.room.client, "transport.play");
	run(room.room.client, "audio.render", {{"frames", 4092}});
	REQUIRE(room.set({{"file", sofaFile("decoder-48000hz-flipped.sofa")}}).at("available") == true);
	run(room.room.client, "audio.render", {{"frames", 600}});
	run(room.room.client, "transport.stop");
	for (const int output : {2, 3})
	{
		const std::vector<float> samples = room.room.output(output, 0, 4692);
		double peak = 0.0;
		double most = 0.0;
		for (size_t i = 0; i < samples.size(); ++i)
		{
			peak = std::max(peak, static_cast<double>(std::abs(samples[i])));
			if (i > 0)
				most = std::max(most, static_cast<double>(std::abs(samples[i] - samples[i - 1])));
		}
		INFO("peak " << peak << " step " << most);
		const double steepest = peak * (2.0 * g_pi * 2000.0 / 48000.0);
		CHECK(peak > 0.05);
		CHECK(most < steepest + (peak * 0.02) + 0.01);
	}
}
