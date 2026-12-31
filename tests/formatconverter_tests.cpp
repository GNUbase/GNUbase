// SPDX-License-Identifier: GPL-3.0-or-later
#include "engine/audio/downmix.h"
#include "engine/document/channelformat.h"
#include "engine/document/formatconverter.h"
#include "engine/engine.h"
#include "testutils/testutils.h"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <string>
#include <utility>
#include <vector>

using namespace gnubase::engine;
using Catch::Approx;
using Catch::Matchers::ContainsSubstring;

namespace
{
	// The levels of the reference's downmix tables.
	const double g_minus3 = std::pow(10.0, -3.0103 / 20.0);
	const double g_minus6 = std::pow(10.0, -6.0206 / 20.0);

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

	// The project's channel with that id, as project.get shows it.
	Json channelOf(Client& client, ObjectId channel)
	{
		Json found;
		for (const Json& shown : run(client, "project.get").at("channels"))
			if (shown.at("id").get<ObjectId>() == channel)
				found = shown;
		REQUIRE(!found.is_null());
		return found;
	}

	std::vector<ChannelFormat> speakerFormats()
	{
		std::vector<ChannelFormat> formats;
		for (const std::string& name : formatNames())
			if (const auto format = formatFromName(name); format.has_value() && ambisonicsOrder(*format) == 0)
				formats.push_back(*format);
		return formats;
	}
}

TEST_CASE("the format converter's defaults are the downmix tables, gain for gain", "[unit]")
{
	// A project that changes none of the converter's settings sounds as it did before the converter existed: every
	// pair of speaker formats gives the table's gains, bit for bit.
	for (const ChannelFormat from : speakerFormats())
		for (const ChannelFormat to : speakerFormats())
		{
			INFO(formatName(from) << " to " << formatName(to));
			const std::vector<float> plain = conversionGains(from, to, g_minus3);
			const std::vector<float> converted = formatConverterGains(from, to, FormatConverter{}, g_minus3);
			REQUIRE(converted.size() == plain.size());
			for (size_t g = 0; g < plain.size(); ++g)
				CHECK(converted[g] == plain[g]);
		}
	// And the converter takes the place of the panner exactly where a wider channel reaches a narrower destination.
	CHECK(formatConverterNeeded(ChannelFormat::Surround51, ChannelFormat::Stereo));
	CHECK(formatConverterNeeded(ChannelFormat::Surround71, ChannelFormat::Surround51));
	CHECK(formatConverterNeeded(ChannelFormat::Surround514, ChannelFormat::Surround50));
	CHECK(pannerFor(ChannelFormat::Surround51, ChannelFormat::Stereo) == Panner::Converter);
	CHECK(pannerOutput(Panner::Converter, ChannelFormat::Stereo) == ChannelFormat::Stereo);
	// A stereo channel into a mono destination keeps its panner, and Ambisonics decodes.
	CHECK(!formatConverterNeeded(ChannelFormat::Stereo, ChannelFormat::Mono));
	CHECK(pannerFor(ChannelFormat::Stereo, ChannelFormat::Mono) == Panner::Stereo);
	CHECK(!formatConverterNeeded(ChannelFormat::Ambisonics3, ChannelFormat::Stereo));
	CHECK(pannerFor(ChannelFormat::Ambisonics3, ChannelFormat::Stereo) == Panner::Decoder);
	// Narrower and wider destinations convert as they did, and a send keeps the graph's conversion.
	CHECK(!formatConverterNeeded(ChannelFormat::Stereo, ChannelFormat::Surround51));
	CHECK(formatConverterNeeded(ChannelFormat::Surround51, ChannelFormat::Stereo));
	CHECK(sendPannerFor(ChannelFormat::Surround51, ChannelFormat::Stereo) == Panner::None);
}

TEST_CASE("the converter's levels, solo and mute states and its listens shape its downmix", "[unit]")
{
	FormatConverter settings;
	// A 5.1 downmix into stereo: L, C, LFE and Ls into the left side, R, C, LFE and Rs into the right one.
	const auto gain = [](const std::vector<float>& gains, ChannelFormat from, ChannelFormat to, Speaker out, Speaker in)
	{
		const std::vector<Speaker>& sources = speakers(from);
		const std::vector<Speaker>& targets = speakers(to);
		const auto column = static_cast<size_t>(std::find(sources.begin(), sources.end(), in) - sources.begin());
		const auto row = static_cast<size_t>(std::find(targets.begin(), targets.end(), out) - targets.begin());
		return gains[(row * sources.size()) + column];
	};
	{
		const std::vector<float> gains =
			formatConverterGains(ChannelFormat::Surround51, ChannelFormat::Stereo, settings, g_minus3);
		CHECK(gain(gains, ChannelFormat::Surround51, ChannelFormat::Stereo, Speaker::L, Speaker::C) ==
			Approx(g_minus3).epsilon(1e-6));
		CHECK(gain(gains, ChannelFormat::Surround51, ChannelFormat::Stereo, Speaker::L, Speaker::Ls) ==
			Approx(0.5).epsilon(1e-6));
	}
	// Center Level sets the front center channel's level, and the global gain scales every output channel.
	settings.centerLevel = -6.0206;
	settings.globalGain = -6.0206;
	{
		const std::vector<float> gains =
			formatConverterGains(ChannelFormat::Surround51, ChannelFormat::Stereo, settings, g_minus3);
		CHECK(gain(gains, ChannelFormat::Surround51, ChannelFormat::Stereo, Speaker::L, Speaker::C) ==
			Approx(g_minus3 * 0.5 * 0.5).epsilon(1e-5));
		CHECK(gain(gains, ChannelFormat::Surround51, ChannelFormat::Stereo, Speaker::L, Speaker::L) ==
			Approx(0.5).epsilon(1e-6));
		// The surround channel's level scales the surround channels, and the LFE's the LFE channel.
		settings.surroundLevel = -6.0206;
		settings.lfeLevel = -144.0;
		const std::vector<float> quieter =
			formatConverterGains(ChannelFormat::Surround51, ChannelFormat::Stereo, settings, g_minus3);
		CHECK(gain(quieter, ChannelFormat::Surround51, ChannelFormat::Stereo, Speaker::L, Speaker::Ls) ==
			Approx(0.25 * 0.5).epsilon(1e-5));
		CHECK(gain(quieter, ChannelFormat::Surround51, ChannelFormat::Stereo, Speaker::L, Speaker::Lfe) ==
			Approx(0.0f).margin(1e-9));
	}
	// Muting an input channel silences it everywhere; soloing one plays it alone.
	settings = FormatConverter{};
	settings.inputs.at(Speaker::Ls) = SpeakerStates::Mute;
	{
		const std::vector<float> gains =
			formatConverterGains(ChannelFormat::Surround51, ChannelFormat::Stereo, settings, g_minus3);
		CHECK(gain(gains, ChannelFormat::Surround51, ChannelFormat::Stereo, Speaker::L, Speaker::Ls) == 0.0f);
		CHECK(gain(gains, ChannelFormat::Surround51, ChannelFormat::Stereo, Speaker::R, Speaker::Rs) != 0.0f);
	}
	settings = FormatConverter{};
	settings.inputs.at(Speaker::C) = SpeakerStates::Solo;
	{
		const std::vector<float> gains =
			formatConverterGains(ChannelFormat::Surround51, ChannelFormat::Stereo, settings, g_minus3);
		for (const Speaker speaker : {Speaker::L, Speaker::R, Speaker::Lfe, Speaker::Ls, Speaker::Rs})
			CHECK(gain(gains, ChannelFormat::Surround51, ChannelFormat::Stereo, Speaker::L, speaker) == 0.0f);
		CHECK(gain(gains, ChannelFormat::Surround51, ChannelFormat::Stereo, Speaker::L, Speaker::C) != 0.0f);
	}
	// Muting an output channel silences that side of the downmix.
	settings = FormatConverter{};
	settings.outputs.at(Speaker::R) = SpeakerStates::Mute;
	{
		const std::vector<float> gains =
			formatConverterGains(ChannelFormat::Surround51, ChannelFormat::Stereo, settings, g_minus3);
		for (const Speaker speaker : {Speaker::L, Speaker::R, Speaker::C, Speaker::Lfe, Speaker::Ls, Speaker::Rs})
			CHECK(gain(gains, ChannelFormat::Surround51, ChannelFormat::Stereo, Speaker::R, speaker) == 0.0f);
	}
	// Listen to Solo Channels on Center Channel routes what plays to the center speaker, or in equal parts to the
	// left and right ones where the destination has no center channel.
	settings = FormatConverter{};
	settings.listenToCenter = true;
	settings.soloLfe = true;
	{
		const std::vector<float> toStereo =
			formatConverterGains(ChannelFormat::Surround51, ChannelFormat::Stereo, settings, g_minus3);
		CHECK(gain(toStereo, ChannelFormat::Surround51, ChannelFormat::Stereo, Speaker::L, Speaker::Lfe) ==
			Approx(static_cast<float>(g_minus3)).epsilon(1e-6));
		const std::vector<float> toSurround50 =
			formatConverterGains(ChannelFormat::Surround51, ChannelFormat::Surround50, settings, g_minus3);
		CHECK(gain(toSurround50, ChannelFormat::Surround51, ChannelFormat::Surround50, Speaker::C, Speaker::Lfe) ==
			Approx(1.0f).epsilon(1e-6));
	}
	// Listen to Surround Channels on Front Channels plays the surround and side channels alone, through the front
	// speakers.
	settings = FormatConverter{};
	settings.listenSurroundFront = true;
	{
		const std::vector<float> gains =
			formatConverterGains(ChannelFormat::Surround71, ChannelFormat::Stereo, settings, g_minus3);
		CHECK(gain(gains, ChannelFormat::Surround71, ChannelFormat::Stereo, Speaker::L, Speaker::L) == 0.0f);
		CHECK(gain(gains, ChannelFormat::Surround71, ChannelFormat::Stereo, Speaker::L, Speaker::Ls) != 0.0f);
		CHECK(gain(gains, ChannelFormat::Surround71, ChannelFormat::Stereo, Speaker::L, Speaker::Sl) != 0.0f);
	}
	// The solo buttons of the center section solo the channels of their kind.
	settings = FormatConverter{};
	settings.soloFront = true;
	{
		const std::vector<float> gains =
			formatConverterGains(ChannelFormat::Surround51, ChannelFormat::Stereo, settings, g_minus3);
		CHECK(gain(gains, ChannelFormat::Surround51, ChannelFormat::Stereo, Speaker::L, Speaker::L) != 0.0f);
		CHECK(gain(gains, ChannelFormat::Surround51, ChannelFormat::Stereo, Speaker::L, Speaker::Ls) == 0.0f);
		CHECK(gain(gains, ChannelFormat::Surround51, ChannelFormat::Stereo, Speaker::L, Speaker::C) != 0.0f);
	}
	// The Lt/Rt matrix encoding puts each surround channel in both outputs, with opposite signs and at 1 and b / a.
	settings = FormatConverter{};
	settings.ltRt = true;
	settings.surroundLevel = downmix::g_ltRtSurroundLevel;
	{
		const std::vector<float> gains =
			formatConverterGains(ChannelFormat::Surround51, ChannelFormat::Stereo, settings, g_minus3);
		const float a = static_cast<float>(std::pow(10.0, downmix::g_ltRtSurroundLevel / 20.0));
		CHECK(gain(gains, ChannelFormat::Surround51, ChannelFormat::Stereo, Speaker::L, Speaker::Ls) ==
			Approx(-a).epsilon(1e-6));
		CHECK(gain(gains, ChannelFormat::Surround51, ChannelFormat::Stereo, Speaker::R, Speaker::Rs) ==
			Approx(a).epsilon(1e-6));
		CHECK(gain(gains, ChannelFormat::Surround51, ChannelFormat::Stereo, Speaker::R, Speaker::Ls) > 0.0f);
		CHECK(gain(gains, ChannelFormat::Surround51, ChannelFormat::Stereo, Speaker::L, Speaker::Rs) < 0.0f);
		// The front channels stay as the plain fold leaves them.
		CHECK(gain(gains, ChannelFormat::Surround51, ChannelFormat::Stereo, Speaker::L, Speaker::C) ==
			Approx(g_minus3).epsilon(1e-6));
	}
}

TEST_CASE("the low-pass on the LFE channel and the phase shift of the surround channels", "[unit]")
{
	downmix::Filters filters;
	filters.build(ChannelFormat::Surround51, 48000.0, true, true);
	REQUIRE(filters.lowPass);
	REQUIRE(filters.phaseShift);
	CHECK(filters.lfe == 3);                   // L R C LFE Ls Rs
	CHECK(filters.sectionsOf(3)[0].b0 != 1.0); // the LFE channel's low-pass, and the front channels' branch
	CHECK(filters.sectionsOf(0).size() == downmix::g_frontTurnCorners.size());
	CHECK(filters.sectionsOf(4).size() == downmix::g_surroundTurnCorners.size()); // Ls takes the surround branch
	// The low-pass turns 1 kHz down and keeps 50 Hz, and the phase shift moves 1 kHz by about 90 degrees.
	const auto response = [](const downmix::Filters& shape, size_t channel, double frequency)
	{
		downmix::FilterStates states;
		states.settle(ChannelFormat::Surround51, 48000.0, shape);
		constexpr int frames = 8192;
		double real = 0.0;
		double imaginary = 0.0;
		for (int i = 0; i < frames; ++i)
		{
			const double phase = 2.0 * 3.14159265358979323846 * frequency * static_cast<double>(i) / 48000.0;
			const float out = states.filter(shape, channel, static_cast<float>(std::sin(phase)));
			if (i < frames / 2)
				continue;
			real += static_cast<double>(out) * std::cos(phase);
			imaginary -= static_cast<double>(out) * std::sin(phase);
		}
		return std::pair{
			std::hypot(real, imaginary) / (frames / 2), std::atan2(imaginary, real) * 180.0 / 3.14159265358979323846};
	};
	{
		downmix::Filters lowPass;
		lowPass.build(ChannelFormat::Surround51, 48000.0, true, false);
		const auto [lowGain, lowPhase] = response(lowPass, 3, 50.0);
		const auto [highGain, highPhase] = response(lowPass, 3, 4000.0);
		(void)lowPhase;
		(void)highPhase;
		CHECK(highGain < lowGain * 0.2);
		CHECK(lowGain == Approx(1.0).margin(0.05));
	}
	{
		downmix::Filters shift;
		shift.build(ChannelFormat::Surround51, 48000.0, false, true);
		const auto [frontGain, frontPhase] = response(shift, 0, 1000.0);
		const auto [surroundGain, surroundPhase] = response(shift, 4, 1000.0);
		(void)frontGain;
		(void)surroundGain;
		const double difference = std::abs(surroundPhase - frontPhase);
		CHECK(difference > 60.0);
		CHECK(difference < 120.0);
	}
}

TEST_CASE("a channel's format converter plays its downmix where the graph converted before", "[integration]")
{
	// Every device input carries the same sine; a 5.1 track plays it on the stereo output, whose left side gets L, C,
	// LFE and Ls of the downmix, and whose right one R, C, LFE and Rs.
	const auto render = [](const Json& converter)
	{
		Engine engine;
		Client client(engine);
		run(client, "audio.setDevice",
			{{"blockSize", 64}, {"inputChannels", 6}, {"captureSeconds", 1},
				{"input", {{"processor", "sine"}, {"parameters", {{"Frequency", 441.0}, {"Level", 0.1}}}}}});
		const Json track = run(client, "track.add", {{"type", "audio"}, {"format", "5.1"}});
		const Json bus = run(client, "bus.add", {{"direction", "input"}, {"name", "5.1 In"}, {"format", "5.1"}});
		Json parameters = {
			{"channel", track.at("channel").at("id")}, {"monitor", true}, {"input", bus.at("bus").at("id")}};
		if (!converter.empty())
			parameters["converter"] = converter;
		run(client, "channel.set", parameters);
		run(client, "audio.render", {{"frames", 1000}});
		std::vector<std::vector<float>> sides;
		for (int channel = 0; channel < 2; ++channel)
			sides.push_back(run(client, "audio.capture", {{"channel", channel}, {"start", 0}, {"frames", 1000}})
					.at("samples")
					.get<std::vector<float>>());
		return sides;
	};
	const std::vector<std::vector<float>> plain = render(Json::object());
	const std::vector<std::vector<float>> centerDown = render({{"centerLevel", -6.0206}});
	const std::vector<std::vector<float>> rightMuted = render({{"outputs", {{"mute", Json::array({"R"})}}}});
	// Every source channel carries the same sine, so the two sides add up the same terms in the same order and come
	// out bit for bit equal: the downmix the tables give, as the graph summed it before the converter existed.
	float peak = 0.0f;
	size_t uneven = 0;
	size_t notMuted = 0;
	size_t louderOrEqual = 0;
	for (size_t i = 1; i < 1000; ++i) // the sine starts at 0, where both sides are
	{
		peak = std::max(peak, std::abs(plain[0][i]));
		if (plain[0][i] != plain[1][i])
			++uneven;
		// The center's level is the only difference: the same sine folds with a lower center, so the left side stays
		// below the one the plain tables give, frame by frame.
		if (std::abs(centerDown[0][i]) >= std::abs(plain[0][i]))
			++louderOrEqual;
		if (rightMuted[1][i] != 0.0f)
			++notMuted;
	}
	CHECK(peak > 0.09f);
	CHECK(uneven == 0);
	CHECK(notMuted == 0);
	CHECK(louderOrEqual == 0);
}

TEST_CASE("the format converter's settings are saved with the channel", "[integration]")
{
	gnubase::test::TempDir dir;
	Engine engine;
	Client client(engine);
	run(client, "audio.setDevice", {{"blockSize", 64}, {"inputChannels", 0}});
	const Json surround = run(client, "bus.add", {{"direction", "output"}, {"name", "Surround"}, {"format", "5.1"}});
	const Json stereo = run(client, "bus.add", {{"direction", "output"}, {"name", "Stereo"}, {"format", "stereo"}});
	const Json track = run(client, "track.add", {{"type", "audio"}, {"format", "5.1"}});
	const ObjectId channel = track.at("channel").at("id").get<ObjectId>();

	// A 5.1 channel on a stereo bus has the converter instead of a panner; the settings come back as they were set.
	run(client, "channel.set", {{"channel", channel}, {"output", stereo.at("bus").at("id").get<ObjectId>()}});
	const Json mutedRight = {{"mute", Json::array({"R"})}};
	Json converter;
	converter["centerLevel"] = -6.0;
	converter["surroundLevel"] = -1.2;
	converter["gain"] = -3.0;
	converter["ltRt"] = true;
	converter["ltRtPhaseShift"] = true;
	converter["lfeLowPass"] = true;
	converter["soloSurround"] = true;
	converter["inputs"] = mutedRight;
	run(client, "channel.set", {{"channel", channel}, {"converter", converter}});
	const Json shown = channelOf(client, channel);
	INFO("channel " << shown.dump());
	CHECK(shown.contains("converter"));
	CHECK(shown.at("converter").at("centerLevel").get<double>() == Approx(-6.0));
	CHECK(shown.at("converter").at("surroundLevel").get<double>() == Approx(-1.2));
	CHECK(shown.at("converter").at("gain").get<double>() == Approx(-3.0));
	CHECK(shown.at("converter").at("ltRt").get<bool>());
	CHECK(shown.at("converter").at("ltRtPhaseShift").get<bool>());
	CHECK(shown.at("converter").at("lfeLowPass").get<bool>());
	CHECK(shown.at("converter").at("soloSurround").get<bool>());
	CHECK(shown.at("converter").at("inputs").at("mute").at(0).get<std::string>() == "R");
	// A change is one undo step, and values outside a level's ends or a speaker name are refused.
	run(client, "channel.set", {{"channel", channel}, {"converter", {{"centerLevel", -3.0}}}});
	CHECK(channelOf(client, channel).at("converter").at("centerLevel").get<double>() == Approx(-3.0));
	run(client, "history.undo");
	CHECK(channelOf(client, channel).at("converter").at("centerLevel").get<double>() == Approx(-6.0));
	CHECK_THAT(reject(client, "channel.set", {{"channel", channel}, {"converter", {{"centerLevel", 40.0}}}}),
		ContainsSubstring("centerLevel"));
	CHECK_THAT(reject(client, "channel.set",
				   {{"channel", channel}, {"converter", {{"inputs", {{"mute", Json::array({"Xx"})}}}}}}),
		ContainsSubstring("Xx"));
	// The settings stay where the channel has no converter, for the next destination that needs one.
	run(client, "channel.set", {{"channel", channel}, {"output", surround.at("bus").at("id").get<ObjectId>()}});
	CHECK(channelOf(client, channel).at("converter").at("centerLevel").get<double>() == Approx(-6.0));
}
