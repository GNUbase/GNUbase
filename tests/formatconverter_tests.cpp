// SPDX-License-Identifier: GPL-3.0-or-later
#include "engine/audio/downmix.h"
#include "engine/audiofile/audiofile.h"
#include "engine/document/channelformat.h"
#include "engine/document/formatconverter.h"
#include "engine/document/stripparameters.h"
#include "engine/engine.h"
#include "testutils/heldjob.h"
#include "testutils/testutils.h"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_floating_point.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <filesystem>
#include <memory>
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
	// The frames a changed gain glides over, 5 ms at the 48 kHz the tests render at.
	const size_t g_glideFrames = 240;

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
		const Json project = run(client, "project.get"); // the channels of a temporary would be gone before the loop
		Json found;
		for (const Json& shown : project.at("channels"))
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
		// -144 dB, the bottom of the level's range, leaves a factor of 6.3e-8: the LFE channel is off.
		CHECK(std::abs(gain(quieter, ChannelFormat::Surround51, ChannelFormat::Stereo, Speaker::L, Speaker::Lfe)) <
			1e-6f);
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
	// speakers, each one on the front speaker of its side at -6.02 dB, as the Control Room's listen folds them.
	settings = FormatConverter{};
	settings.listenSurroundFront = true;
	{
		const std::vector<float> gains =
			formatConverterGains(ChannelFormat::Surround71, ChannelFormat::Stereo, settings, g_minus3);
		CHECK(gain(gains, ChannelFormat::Surround71, ChannelFormat::Stereo, Speaker::L, Speaker::L) == 0.0f);
		CHECK(gain(gains, ChannelFormat::Surround71, ChannelFormat::Stereo, Speaker::L, Speaker::Ls) ==
			Approx(0.5).epsilon(1e-6));
		CHECK(gain(gains, ChannelFormat::Surround71, ChannelFormat::Stereo, Speaker::L, Speaker::Sl) ==
			Approx(0.5).epsilon(1e-6));
		CHECK(gain(gains, ChannelFormat::Surround71, ChannelFormat::Stereo, Speaker::R, Speaker::Rs) ==
			Approx(0.5).epsilon(1e-6));
		CHECK(gain(gains, ChannelFormat::Surround71, ChannelFormat::Stereo, Speaker::R, Speaker::Sr) ==
			Approx(0.5).epsilon(1e-6));
		CHECK(gain(gains, ChannelFormat::Surround71, ChannelFormat::Stereo, Speaker::R, Speaker::Ls) == 0.0f);
		// Into 5.1 the surround speakers carry nothing either: their channels reach the fronts of their sides.
		const std::vector<float> to50Plus =
			formatConverterGains(ChannelFormat::Surround71, ChannelFormat::Surround51, settings, g_minus3);
		CHECK(gain(to50Plus, ChannelFormat::Surround71, ChannelFormat::Surround51, Speaker::L, Speaker::Ls) ==
			Approx(0.5).epsilon(1e-6));
		CHECK(gain(to50Plus, ChannelFormat::Surround71, ChannelFormat::Surround51, Speaker::L, Speaker::Sl) ==
			Approx(0.5).epsilon(1e-6));
		CHECK(gain(to50Plus, ChannelFormat::Surround71, ChannelFormat::Surround51, Speaker::R, Speaker::Rs) ==
			Approx(0.5).epsilon(1e-6));
		CHECK(gain(to50Plus, ChannelFormat::Surround71, ChannelFormat::Surround51, Speaker::R, Speaker::Sr) ==
			Approx(0.5).epsilon(1e-6));
		CHECK(gain(to50Plus, ChannelFormat::Surround71, ChannelFormat::Surround51, Speaker::Ls, Speaker::Ls) == 0.0f);
		CHECK(gain(to50Plus, ChannelFormat::Surround71, ChannelFormat::Surround51, Speaker::L, Speaker::C) == 0.0f);
		// The surround level scales them, as it does the fold into the front speakers on the busses.
		settings.surroundLevel = -6.0206;
		settings.sideLevel = -6.0206;
		const std::vector<float> quieter =
			formatConverterGains(ChannelFormat::Surround71, ChannelFormat::Surround51, settings, g_minus3);
		CHECK(gain(quieter, ChannelFormat::Surround71, ChannelFormat::Surround51, Speaker::L, Speaker::Ls) ==
			Approx(0.25).epsilon(1e-5));
		CHECK(gain(quieter, ChannelFormat::Surround71, ChannelFormat::Surround51, Speaker::R, Speaker::Sr) ==
			Approx(0.25).epsilon(1e-5));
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
		const auto a = static_cast<float>(std::pow(10.0, downmix::g_ltRtSurroundLevel / 20.0));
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
				continue; // the states' transient, before the sine comes out as it is
			real += static_cast<double>(out) * std::cos(phase);
			imaginary -= static_cast<double>(out) * std::sin(phase);
		}
		// The second half's samples add up to half of their count times the sine's amplitude for each of the two
		// sums, so their magnitude over the half is twice what the sums say.
		return std::pair{
			std::hypot(real, imaginary) / (frames / 4.0), std::atan2(imaginary, real) * 180.0 / 3.14159265358979323846};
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
		sides.reserve(2);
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
	// The sine starts at 0, where both sides are, and the first frames glide from the gains of the graph before the
	// channel set its converter, as a change while playing does (#188).
	for (size_t i = 256; i < 1000; ++i)
	{
		peak = std::max(peak, std::abs(plain[0][i]));
		if (plain[0][i] != plain[1][i])
			++uneven;
		// The center's level is the only difference: the same sine folds with a lower center, so the left side stays
		// below the one the plain tables give, frame by frame. Nothing compares before the sine starts.
		if (plain[0][i] != 0.0f && std::abs(centerDown[0][i]) >= std::abs(plain[0][i]))
			++louderOrEqual;
		// A changed gain glides over 5 ms, so the muted right side is silent from where the glide ends.
		if (i >= g_glideFrames && rightMuted[1][i] != 0.0f)
			++notMuted;
	}
	CHECK(peak > 0.09f);
	CHECK(uneven == 0);
	CHECK(notMuted == 0);
	CHECK(louderOrEqual == 0);
}

TEST_CASE("the format converter's settings are saved with the channel", "[integration]")
{
	const gnubase::test::TempDir dir;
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

TEST_CASE("the converter's settings and the Channel Panner choice follow a linked group's pan", "[integration]")
{
	Engine engine;
	Client client(engine);
	run(client, "audio.setDevice", {{"blockSize", 64}, {"inputChannels", 0}});
	const Json surround = run(client, "bus.add", {{"direction", "output"}, {"name", "Surround"}, {"format", "5.1"}});
	const Json stereo = run(client, "bus.add", {{"direction", "output"}, {"name", "Stereo"}, {"format", "stereo"}});
	const auto trackOn = [&client](const std::string& format, ObjectId output)
	{
		const ObjectId channel = run(client, "track.add", {{"type", "audio"}, {"format", format}})
									 .at("channel")
									 .at("id")
									 .get<ObjectId>();
		run(client, "channel.set", {{"channel", channel}, {"output", output}});
		return channel;
	};
	const auto converterOf = [&client](ObjectId channel)
	{ return channelOf(client, channel).value("converter", Json::object()); };

	// Two 5.1 channels into the stereo mix, which play the converter: its settings go with the pan (p. 831).
	const ObjectId first = trackOn("5.1", stereo.at("bus").at("id").get<ObjectId>());
	const ObjectId second = trackOn("5.1", stereo.at("bus").at("id").get<ObjectId>());
	run(client, "linkGroup.add", {{"channels", {first, second}}, {"pan", true}});
	run(client, "channel.set", {{"channel", first}, {"converter", {{"centerLevel", -6.0}}}});
	CHECK(converterOf(second).value("centerLevel", 0.0) == Approx(-6.0));
	// A level moves by as much as the channel's moved.
	run(client, "channel.set", {{"channel", first}, {"converter", {{"centerLevel", -9.0}}}});
	CHECK(converterOf(second).value("centerLevel", 0.0) == Approx(-9.0));
	// The switches and the speaker states the change names come as the channel has them now.
	run(client, "channel.set", {{"channel", first},
								   {"converter",
									   {{"soloSurround", true}, {"inputs", {{"mute", Json::array({"R"})}}}}}});
	CHECK(converterOf(second).value("soloSurround", false) == true);
	CHECK(converterOf(second).at("inputs").at("mute") == Json::array({"R"}));
	// With absolute, the whole setting comes as the channel's is.
	run(client, "channel.set", {{"channel", first}, {"converter", {{"centerLevel", 0.0}}}, {"absolute", true}});
	CHECK(converterOf(second).value("centerLevel", 0.0) == Approx(0.0));
	CHECK(converterOf(second).value("soloSurround", false) == true);
	// A group that doesn't link the pan leaves the converter alone.
	const ObjectId third = trackOn("5.1", stereo.at("bus").at("id").get<ObjectId>());
	run(client, "linkGroup.add", {{"channels", {first, third}}, {"pan", false}});
	run(client, "channel.set", {{"channel", first}, {"converter", {{"centerLevel", -4.0}}}});
	CHECK(converterOf(third).value("centerLevel", 0.0) == Approx(0.0));

	// The Channel Panner submenu's choice is part of the pan (pp. 831-833): two stereo channels into the surround
	// mix, where the converter is the alternative to the surround panner.
	const ObjectId left = trackOn("stereo", surround.at("bus").at("id").get<ObjectId>());
	const ObjectId right = trackOn("stereo", surround.at("bus").at("id").get<ObjectId>());
	run(client, "linkGroup.add", {{"channels", {left, right}}, {"pan", true}});
	run(client, "channel.set", {{"channel", left}, {"channelPanner", "converter"}});
	CHECK(channelOf(client, right).value("channelPanner", std::string("panner")) == "converter");
	CHECK(channelOf(client, third).value("channelPanner", std::string("panner")) == "panner");
	run(client, "history.undo");
	CHECK(channelOf(client, right).value("channelPanner", std::string("panner")) == "panner");
}

namespace
{
	namespace fs = std::filesystem;

	// A project whose tracks play clips of a constant level per channel, through a stereo main mix.
	class ConstantProject
	{
	public:
		explicit ConstantProject(int outputChannels = 2)
		{
			run(client, "audio.setDevice",
				{{"blockSize", 64}, {"captureSeconds", 1}, {"inputChannels", 0}, {"outputChannels", outputChannels}});
		}

		// A track of the format, whose clip carries the level of each of its channels, in the format's order.
		ObjectId addTrack(const std::string& format, const std::vector<float>& levels, int64_t length = 4000)
		{
			const ChannelFormat arrangement = formatFromName(format).value_or(ChannelFormat::None);
			REQUIRE(arrangement != ChannelFormat::None);
			const int channels = channelCount(arrangement);
			REQUIRE(levels.size() == static_cast<size_t>(channels));
			gnubase::test::Audio audio;
			audio.channels = channels;
			for (int64_t frame = 0; frame < length; ++frame)
				for (int c = 0; c < channels; ++c)
					audio.samples.push_back(levels[static_cast<size_t>(c)]);
			const fs::path file = media.path() / (format + ".wav");
			gnubase::test::writeWav(file, audio);
			const Json added = run(client, "media.add", {{"path", file.u8string()}});
			const Json clip = run(client, "clip.add", {{"media", added.at("media").at("id")}});
			const Json track =
				run(client, "track.add", {{"type", "audio"}, {"format", format}, {"timeBase", "linear"}});
			run(client, "audioEvent.add",
				{{"track", track.at("track").at("id")}, {"clip", clip.at("clip").at("id")}, {"position", 0},
					{"offset", 0}, {"length", length}});
			return track.at("channel").at("id").get<ObjectId>();
		}

		// Plays frames of the project from its start and gives them per output channel, as the device captured them.
		std::vector<std::vector<float>> playing(int64_t frames, int channels)
		{
			run(client, "transport.locate", {{"position", 0}});
			run(client, "transport.play");
			run(client, "audio.render", {{"frames", frames}});
			run(client, "transport.stop");
			std::vector<std::vector<float>> captured;
			captured.reserve(static_cast<size_t>(channels));
			for (int c = 0; c < channels; ++c)
				captured.push_back(run(client, "audio.capture", {{"channel", c}, {"start", 0}, {"frames", frames}})
						.at("samples")
						.get<std::vector<float>>());
			return captured;
		}

		// The one file an export of these parameters writes.
		std::string exported(Json parameters)
		{
			parameters["folder"] = folder.path().u8string();
			parameters["name"] = "mix";
			const Json started = run(client, "mixdown.export", std::move(parameters));
			const Json job = gnubase::test::waitForJob(client, started.at("job").at("id").get<uint64_t>());
			INFO(job.dump());
			REQUIRE(job.at("state") == "done");
			const Json files = job.at("result").at("files");
			REQUIRE(files.size() == 1);
			return files.at(0).at("path").get<std::string>();
		}

		gnubase::test::TempDir media;
		gnubase::test::TempDir folder;
		Engine engine;
		Client client{engine};
	};

	// A file's channels and its samples, interleaved.
	struct ReadFile
	{
		AudioFileInfo info;
		std::vector<float> samples;
	};

	ReadFile readFile(const std::string& path)
	{
		const std::unique_ptr<AudioFileReader> reader = AudioFileReader::open(path);
		REQUIRE(reader != nullptr);
		ReadFile result{reader->info(), {}};
		result.samples.resize(static_cast<size_t>(result.info.frames) * result.info.channels);
		REQUIRE(reader->read(result.samples.data(), static_cast<size_t>(result.info.frames)) ==
			static_cast<size_t>(result.info.frames));
		return result;
	}
}

TEST_CASE("a channel's output is as wide as its destination, so it exports that wide", "[integration]")
{
	// A 5.1 track on a stereo main mix exports as stereo from its output (p. 835), which the graph's conversion at the
	// destination made six channels of before the converter stood in for the panner.
	ConstantProject project;
	const ObjectId channel = project.addTrack("5.1", {0.1f, 0.2f, 0.3f, 0.4f, 0.5f, 0.6f});
	const ReadFile stereo = readFile(project.exported({{"channels", {channel}}, {"start", 0}, {"end", 1000}}));
	CHECK(stereo.info.channels == 2);
	REQUIRE(stereo.samples.size() == static_cast<size_t>(stereo.info.frames) * 2);
	// The table's fold: L, C and LFE into the left side, R, C and LFE into the right one, and Ls and Rs at -6.02 dB.
	const double center = std::sqrt(0.5);
	const auto left = static_cast<float>(0.1 + (center * 0.3) + (center * 0.4) + (0.5 * 0.5));
	const auto right = static_cast<float>(0.2 + (center * 0.3) + (center * 0.4) + (0.5 * 0.6));
	// The last frame of the thousand, which the clip plays all the way through.
	const size_t last = (static_cast<size_t>(stereo.info.frames) - 1) * 2;
	CHECK(stereo.samples[last] == Approx(left).margin(1e-5));
	CHECK(stereo.samples[last + 1] == Approx(right).margin(1e-5));
	// From before the converter the channel keeps its own six channels.
	const ReadFile own =
		readFile(project.exported({{"channels", {channel}}, {"start", 0}, {"end", 1000}, {"point", "fader"}}));
	CHECK(own.info.channels == 6);
	// A stereo channel puts its audio out as it is, two channels wide.
	const ObjectId stereoChannel = project.addTrack("stereo", {0.25f, -0.25f});
	CHECK(readFile(project.exported({{"channels", {stereoChannel}}, {"start", 0}, {"end", 1000}})).info.channels == 2);
}

TEST_CASE("an export at the panner point leaves the fader and the mute out", "[integration]")
{
	// The panner point is the panner alone, without the gain and the mute (automation.h, p. 835): the converter puts
	// the ungained sum there, as the decoder does.
	ConstantProject project;
	const ObjectId channel = project.addTrack("5.1", {0.1f, 0.2f, 0.3f, 0.4f, 0.5f, 0.6f});
	const ReadFile loud =
		readFile(project.exported({{"channels", {channel}}, {"start", 0}, {"end", 1000}, {"point", "panner"}}));
	run(project.client, "channel.set", {{"channel", channel}, {"volume", -6.0205999}});
	const ReadFile quiet =
		readFile(project.exported({{"channels", {channel}}, {"start", 0}, {"end", 1000}, {"point", "panner"}}));
	// The fader at -6 dB leaves the panner point as it is, and takes the output down by half.
	const ReadFile output = readFile(project.exported({{"channels", {channel}}, {"start", 0}, {"end", 1000}}));
	REQUIRE(loud.info.channels == 2);
	REQUIRE(quiet.info.channels == 2);
	REQUIRE(output.info.channels == 2);
	size_t different = 0;
	size_t notHalf = 0;
	for (size_t frame = 64; frame < 1000; ++frame) // the first block takes the fader's glide
		for (size_t c = 0; c < 2; ++c)
		{
			const size_t at = (frame * 2) + c;
			if (std::abs(quiet.samples[at] - loud.samples[at]) > 1e-6f)
				++different;
			if (std::abs(output.samples[at] - (loud.samples[at] * 0.5f)) > 1e-6f)
				++notHalf;
		}
	CHECK(different == 0);
	CHECK(notHalf == 0);
}

TEST_CASE("a cue send of a wide channel converts its own audio into its cue mix", "[integration]")
{
	// A cue send of a channel wider than its cue mix has the converter of its own (p. 831), so its settings shape the
	// cue mix: with the center channel muted, only L, R, LFE, Ls and Rs reach it.
	ConstantProject project(4);
	const ObjectId channel = project.addTrack("5.1", {0.1f, 0.2f, 0.3f, 0.4f, 0.5f, 0.6f});
	run(project.client, "cue.add", {{"format", "stereo"}, {"ports", {"Output 3", "Output 4"}}});
	run(project.client, "channel.set",
		{{"channel", channel},
			{"cueSends",
				Json::array({{{"cue", 1}, {"on", true}, {"level", 0.0},
					{"converter", {{"inputs", {{"mute", Json::array({"C"})}}}}}}})}});
	// The cue send's converter is the cue send's, not the channel's, and it is saved with it.
	const Json shown = channelOf(project.client, channel);
	REQUIRE(shown.contains("cueSends"));
	REQUIRE(shown.at("cueSends").size() >= 1);
	CHECK(shown.at("cueSends").at(0).at("converter").at("inputs").at("mute").at(0).get<std::string>() == "C");
	CHECK(shown.at("converter").at("inputs").at("mute").empty());
	const std::vector<std::vector<float>> captured = project.playing(1000, 4);
	const double center = std::sqrt(0.5);
	const auto left = static_cast<float>(0.1 + (center * 0.4) + (0.5 * 0.5));
	const auto right = static_cast<float>(0.2 + (center * 0.4) + (0.5 * 0.6));
	// The graph before the cue send had its converter still folded without the mute, so the first frames glide to the
	// muted gains over g_faderSmoothing, as a change while playing does (#188).
	for (size_t frame = 256; frame < 1000; ++frame)
	{
		CHECK(captured[2][frame] == Approx(left).margin(1e-5));
		CHECK(captured[3][frame] == Approx(right).margin(1e-5));
	}
}

TEST_CASE("an ADM bed keeps its own speakers where the converter takes the panner's place", "[integration]")
{
	// A 7.1.2 bed on a stereo main mix keeps its ten channels in the file (p. 843): the bed plays from before its
	// converter, which would leave it as narrow as the mix.
	const gnubase::test::TempDir dir;
	Engine engine;
	Client client(engine);
	run(client, "audio.setDevice", {{"blockSize", 64}, {"inputChannels", 0}, {"outputChannels", 12}});
	const Json mix = run(client, "bus.add", {{"direction", "output"}, {"name", "Mix"}, {"format", "stereo"}});
	const Json bed = run(client, "track.add", {{"type", "group"}, {"name", "Bed"}, {"format", "7.1.2"}});
	const ObjectId channelId = bed.at("channel").at("id").get<ObjectId>();
	run(client, "channel.set", {{"channel", channelId}, {"output", mix.at("bus").at("id").get<ObjectId>()}});
	const fs::path path = dir.path() / "bed.wav";
	const Json started =
		run(client, "adm.export", {{"bed", channelId}, {"path", path.u8string()}, {"start", 0}, {"end", 1000}});
	const Json job = gnubase::test::waitForJob(client, started.at("job").at("id").get<uint64_t>());
	INFO(job.dump());
	REQUIRE(job.at("state") == "done");
	CHECK(job.at("result").at("channels") == 10);
	CHECK(readFile(path.u8string()).info.channels == 10);
}

TEST_CASE("switching the Lt/Rt encoding on sets the surround level", "[integration]")
{
	// Switching the encoding on sets the surround level to -1.2 dB, which is its a, unless the change gives one
	// (p. 835), as the Control Room's presets do.
	Engine engine;
	Client client(engine);
	run(client, "audio.setDevice", {{"blockSize", 64}, {"inputChannels", 0}});
	const Json bus = run(client, "bus.add", {{"direction", "output"}, {"name", "Stereo"}, {"format", "stereo"}});
	const Json track = run(client, "track.add", {{"type", "audio"}, {"format", "5.1"}});
	const ObjectId channel = track.at("channel").at("id").get<ObjectId>();
	run(client, "channel.set", {{"channel", channel}, {"output", bus.at("bus").at("id").get<ObjectId>()}});
	run(client, "channel.set", {{"channel", channel}, {"converter", {{"ltRt", true}}}});
	CHECK(channelOf(client, channel).at("converter").at("surroundLevel").get<double>() == Approx(-1.2));
	// The change that gives a level keeps that one; switching the encoding on again, with no level in the change,
	// sets the surround level once more, as the Control Room's presets do.
	run(client, "channel.set", {{"channel", channel}, {"converter", {{"ltRt", false}, {"surroundLevel", -3.0}}}});
	CHECK(channelOf(client, channel).at("converter").at("surroundLevel").get<double>() == Approx(-3.0));
	run(client, "channel.set", {{"channel", channel}, {"converter", {{"ltRt", true}}}});
	CHECK(channelOf(client, channel).at("converter").at("surroundLevel").get<double>() == Approx(-1.2));
	run(client, "channel.set", {{"channel", channel}, {"converter", {{"surroundLevel", 0.0}, {"ltRt", false}}}});
	run(client, "channel.set", {{"channel", channel}, {"converter", {{"ltRt", true}, {"surroundLevel", -6.0}}}});
	CHECK(channelOf(client, channel).at("converter").at("surroundLevel").get<double>() == Approx(-6.0));
}

TEST_CASE("a channel that moves between destinations of other widths while it plays converts to each", "[integration]")
{
	// A converter has as many gains as its inputs times its outputs, which a destination of another width changes:
	// a 5.1 channel has twelve on the stereo main mix, twenty-four on a quadro output bus and six on a mono one.
	// Only those of the graph that plays are written while the next one is built, so each gets its own (#188), and
	// the channel sounds from the change on as it does when it was on that destination all along.
	const std::vector<float> levels{0.1f, 0.2f, 0.3f, 0.4f, 0.5f, 0.6f};
	const Json quadroPorts = Json::array({"Output 3", "Output 4", "Output 5", "Output 6"});
	const Json monoPorts = Json::array({"Output 7"});
	const auto addOutput = [](Client& client, const char* name, const char* format, const Json& ports)
	{
		return run(client, "bus.add", {{"direction", "output"}, {"name", name}, {"format", format}, {"ports", ports}})
			.at("bus")
			.at("id")
			.get<ObjectId>();
	};
	// The same channel that is on each destination from the start, for the values the moving one must give.
	ConstantProject project(8);
	const ObjectId channel = project.addTrack("5.1", levels, 8000);
	const ObjectId quadro = addOutput(project.client, "Quadro", "quadro", quadroPorts);
	const ObjectId mono = addOutput(project.client, "Mono", "mono", monoPorts);
	ConstantProject quadroOnly(8);
	const ObjectId quadroTrack = quadroOnly.addTrack("5.1", levels, 8000);
	run(quadroOnly.client, "channel.set",
		{{"channel", quadroTrack}, {"output", addOutput(quadroOnly.client, "Quadro", "quadro", quadroPorts)}});
	ConstantProject monoOnly(8);
	const ObjectId monoTrack = monoOnly.addTrack("5.1", levels, 8000);
	run(monoOnly.client, "channel.set",
		{{"channel", monoTrack}, {"output", addOutput(monoOnly.client, "Mono", "mono", monoPorts)}});
	const std::vector<std::vector<float>> quadroFrames = quadroOnly.playing(1024, 8);
	const std::vector<std::vector<float>> monoFrames = monoOnly.playing(1024, 8);
	// The bus the channel is on before it moves, the main mix, to route it back there at the end.
	const ObjectId mainMix = channelOf(project.client, channel).at("output").get<ObjectId>();
	REQUIRE(mainMix != 0);

	run(project.client, "transport.locate", {{"position", 0}});
	run(project.client, "transport.play");
	run(project.client, "audio.render", {{"frames", 512}}); // on the stereo main mix
	run(project.client, "channel.set", {{"channel", channel}, {"output", quadro}});
	run(project.client, "audio.render", {{"frames", 512}}); // on the quadro bus
	run(project.client, "channel.set", {{"channel", channel}, {"output", mono}});
	run(project.client, "audio.render", {{"frames", 512}}); // on the mono bus
	run(project.client, "channel.set", {{"channel", channel}, {"output", mainMix}});
	run(project.client, "audio.render", {{"frames", 512}}); // and back on the stereo main mix
	run(project.client, "transport.stop");
	std::vector<std::vector<float>> playing;
	playing.reserve(8);
	for (int c = 0; c < 8; ++c)
		playing.push_back(run(project.client, "audio.capture", {{"channel", c}, {"start", 0}, {"frames", 2048}})
				.at("samples")
				.get<std::vector<float>>());
	// How many frames of a stretch of a channel aren't the level the same channel has there, off by more than a
	// rounding.
	const auto offLevel = [](const std::vector<float>& samples, size_t from, size_t to, float level)
	{
		size_t off = 0;
		for (size_t frame = from; frame < to; ++frame)
			if (std::abs(samples[frame] - level) > 1e-5f)
				++off;
		return off;
	};
	// The main mix is where the channel starts, and where it is again at the end, at the same level.
	for (size_t c = 0; c < 2; ++c)
	{
		INFO(c);
		const float level = playing[c][256];
		CHECK(level != 0.0f);
		CHECK(offLevel(playing[c], 0, 512, level) == 0);
		CHECK(offLevel(playing[c], 1536, 2048, level) == 0);
		CHECK(offLevel(playing[c], 512, 1536, 0.0f) == 0); // silent while the channel plays elsewhere
	}
	// The quadro bus's four outputs, and the mono bus's one.
	for (size_t c = 2; c < 6; ++c)
	{
		INFO(c);
		const float level = quadroFrames[c][700];
		CHECK(level != 0.0f);
		CHECK(offLevel(playing[c], 512, 1024, level) == 0);
		CHECK(offLevel(playing[c], 0, 512, 0.0f) == 0);
		CHECK(offLevel(playing[c], 1024, 2048, 0.0f) == 0);
	}
	const float monoLevel = monoFrames[6][700];
	CHECK(monoLevel != 0.0f);
	CHECK(offLevel(playing[6], 1024, 1536, monoLevel) == 0);
	CHECK(offLevel(playing[6], 0, 1024, 0.0f) == 0);
	CHECK(offLevel(playing[6], 1536, 2048, 0.0f) == 0);
}

TEST_CASE("a changed level glides over 5 ms instead of jumping at a block's edge", "[integration]")
{
	// A level that changes builds a graph with other gains, which glide from the last block's over g_faderSmoothing
	// (p. 834), as the Control Room's monitors glide theirs: every frame moves on by the same step, whatever the
	// blocks' size, and a change in the middle of one turns the glide from where it is, not from where it started.
	ConstantProject project;
	const ObjectId channel = project.addTrack("5.1", {0.1f, 0.0f, 0.3f, 0.0f, 0.0f, 0.0f}, 8000);
	const auto before = static_cast<float>(0.1 + (std::sqrt(0.5) * 0.3));
	const float after = 0.1f;
	const auto centerAt12 = static_cast<float>(0.1 + (std::sqrt(0.5) * 0.3 * std::pow(10.0, -12.0 / 20.0)));
	run(project.client, "transport.locate", {{"position", 0}});
	run(project.client, "transport.play");
	run(project.client, "audio.render", {{"frames", 1000}});
	run(project.client, "channel.set", {{"channel", channel}, {"converter", {{"centerLevel", -144.0}}}});
	run(project.client, "audio.render", {{"frames", 120}});
	run(project.client, "channel.set", {{"channel", channel}, {"converter", {{"centerLevel", -12.0}}}});
	run(project.client, "audio.render", {{"frames", 880}});
	run(project.client, "transport.stop");
	const std::vector<float> left =
		run(project.client, "audio.capture", {{"channel", 0}, {"start", 0}, {"frames", 2000}})
			.at("samples")
			.get<std::vector<float>>();
	CHECK(left[999] == Approx(before).margin(1e-5));
	CHECK(std::abs(left[1000] - before) < std::abs(left[1000] - after));
	// 5 ms at the project's rate, 240 frames: no two neighbouring samples move on by more than twice the even step.
	// The blocks are 64 frames, so a glide that moved on at their ends would jump by a fifth of the whole change.
	const float step = 2.0f * (before - after) / 240.0f;
	size_t jumps = 0;
	size_t moved = 0;
	for (size_t frame = 999; frame < 1999; ++frame)
	{
		if (std::abs(left[frame + 1] - left[frame]) > step)
			++jumps;
		if (left[frame + 1] != left[frame])
			++moved;
	}
	CHECK(jumps == 0);
	// The first glide was under way when the second came, and the second arrived at its level 240 frames later: 120
	// frames of the first and 240 of the second move on, and no frame in between stands still.
	CHECK(left[1119] < before - 1e-3f);
	CHECK(left[1119] > after + 1e-3f);
	CHECK(left[1400] == Approx(centerAt12).margin(1e-4));
	CHECK(left[1999] == Approx(centerAt12).margin(1e-4));
	CHECK(moved == 360);
}

TEST_CASE("the Channel Panner submenu picks the panner or the converter where both can play", "[unit]")
{
	// The choice's names, as channel.set has them.
	CHECK(channelPannerFromName("panner") == ChannelPanner::Panner);
	CHECK(channelPannerFromName("converter") == ChannelPanner::Converter);
	CHECK(!channelPannerFromName("surround").has_value());
	CHECK(!channelPannerFromName("").has_value());
	CHECK(std::string(channelPannerName(ChannelPanner::Converter)) == "converter");

	// The converter is the panner's alternative where the two formats have other speakers and one of them is wider
	// than stereo (pp. 832-833): mono and stereo keep their panners among themselves (p. 831), and Ambisonics
	// decodes.
	CHECK(converterPannerApplies(ChannelFormat::Stereo, ChannelFormat::Surround51));
	CHECK(converterPannerApplies(ChannelFormat::Mono, ChannelFormat::Surround51));
	CHECK(converterPannerApplies(ChannelFormat::Surround51, ChannelFormat::Stereo));
	CHECK(converterPannerApplies(ChannelFormat::Surround51, ChannelFormat::Surround714));
	CHECK(converterPannerApplies(ChannelFormat::Surround714, ChannelFormat::Surround51));
	CHECK(!converterPannerApplies(ChannelFormat::Mono, ChannelFormat::Stereo));
	CHECK(!converterPannerApplies(ChannelFormat::Stereo, ChannelFormat::Mono));
	CHECK(!converterPannerApplies(ChannelFormat::Stereo, ChannelFormat::Stereo));
	CHECK(!converterPannerApplies(ChannelFormat::Mono, ChannelFormat::Mono));
	CHECK(!converterPannerApplies(ChannelFormat::Ambisonics1, ChannelFormat::Stereo));
	CHECK(!converterPannerApplies(ChannelFormat::Surround51, ChannelFormat::Ambisonics1));
	CHECK(!converterPannerApplies(ChannelFormat::Surround51, ChannelFormat::None));

	// There is a choice where the routing gives a panner of its own: a stereo or mono channel into a wider
	// destination. A channel wider than its destination has the converter anyway, and one wider than stereo that
	// reaches a wider destination is converted where it sums.
	CHECK(channelPannerChoosable(ChannelFormat::Stereo, ChannelFormat::Surround51));
	CHECK(channelPannerChoosable(ChannelFormat::Mono, ChannelFormat::Surround714));
	CHECK(!channelPannerChoosable(ChannelFormat::Surround51, ChannelFormat::Surround714));
	CHECK(!channelPannerChoosable(ChannelFormat::Surround51, ChannelFormat::Stereo));
	CHECK(!channelPannerChoosable(ChannelFormat::Stereo, ChannelFormat::Stereo));

	// What each choice gives.
	CHECK(
		channelPannerFor(ChannelFormat::Stereo, ChannelFormat::Surround51, ChannelPanner::Panner) == Panner::Surround);
	CHECK(channelPannerFor(ChannelFormat::Stereo, ChannelFormat::Surround51, ChannelPanner::Converter) ==
		Panner::Converter);
	CHECK(channelPannerFor(ChannelFormat::Mono, ChannelFormat::Surround714, ChannelPanner::Converter) ==
		Panner::Converter);
	// A channel wider than its destination keeps the converter, whichever the choice.
	CHECK(
		channelPannerFor(ChannelFormat::Surround51, ChannelFormat::Stereo, ChannelPanner::Panner) == Panner::Converter);
	// A choice that doesn't apply to the destination lets the routing's panner play, and stays for a destination it
	// does apply to.
	CHECK(channelPannerFor(ChannelFormat::Stereo, ChannelFormat::Stereo, ChannelPanner::Converter) == Panner::Stereo);
	CHECK(channelPannerFor(ChannelFormat::Mono, ChannelFormat::Stereo, ChannelPanner::Converter) == Panner::Mono);
	CHECK(channelPannerFor(ChannelFormat::Stereo, ChannelFormat::None, ChannelPanner::Converter) == Panner::None);
	CHECK(channelPannerFor(ChannelFormat::Surround51, ChannelFormat::None, ChannelPanner::Converter) == Panner::None);
}

TEST_CASE("a channel plays its panner or its converter, as the Channel Panner submenu says", "[integration]")
{
	Engine engine;
	Client client(engine);
	run(client, "audio.setDevice",
		{{"blockSize", 64}, {"inputChannels", 6}, {"captureSeconds", 1},
			{"input", {{"processor", "sine"}, {"parameters", {{"Frequency", 441.0}, {"Level", 0.1}}}}}});
	const Json input = run(client, "bus.add", {{"direction", "input"}, {"name", "In 5.1"}, {"format", "5.1"}});
	// A stereo track into a 5.1 group, whose output is the stereo main mix: the track's destination is wider than
	// stereo, so the converter is the alternative to its surround panner (p. 832).
	const Json room = run(client, "track.add", {{"type", "group"}, {"name", "Room"}, {"format", "5.1"}});
	const ObjectId group = room.at("channel").at("id").get<ObjectId>();
	const Json track = run(client, "track.add", {{"type", "audio"}, {"format", "stereo"}});
	const ObjectId channel = track.at("channel").at("id").get<ObjectId>();
	run(client, "channel.set",
		{{"channel", channel}, {"monitor", true}, {"input", input.at("bus").at("id").get<ObjectId>()},
			{"output", group}});

	// The peak of the stereo main mix's left side after a moment of the sine. Every run plays the next 1000 frames,
	// so a run never compares frames that played before it.
	size_t played = 0;
	const auto leftPeak = [&client, &played]
	{
		run(client, "audio.render", {{"frames", 1000}});
		const std::vector<float> samples =
			run(client, "audio.capture", {{"channel", 0}, {"start", played}, {"frames", 1000}})
				.at("samples")
				.get<std::vector<float>>();
		played += 1000;
		float peak = 0.0f;
		for (const float sample : samples)
			peak = std::max(peak, std::abs(sample));
		return peak;
	};
	// The default choice is the surround panner, which places the stereo source on L and R, the group's own
	// speakers, at unity. The converter's global gain is 6 dB down, which the panner's settings leave alone: what
	// tells the two apart is that the converter plays its level and no more.
	run(client, "channel.set", {{"channel", channel}, {"converter", {{"gain", -6.0}}}});
	const float panned = leftPeak();
	INFO("panned " << panned);
	REQUIRE(panned > 0.05f);
	// Chosen, the converter plays instead, at half the level. Its gains glide over 5 ms, so a moment passes before
	// the level settles.
	run(client, "channel.set", {{"channel", channel}, {"channelPanner", "converter"}});
	CHECK(channelOf(client, channel).at("channelPanner") == "converter");
	leftPeak();
	const float converted = leftPeak();
	INFO("converted " << converted);
	const auto sixDown = static_cast<float>(std::pow(10.0, -6.0 / 20.0));
	CHECK_THAT(converted, Catch::Matchers::WithinRel(panned * sixDown, 0.002f));

	// The choice takes the surround panner's parameters with it: listed while it plays, gone with the converter,
	// which offers the pan alone (pp. 831-835).
	const auto surroundParameters = [&]
	{
		int count = 0;
		const Json list = run(client, "parameter.list", {{"channel", channel}});
		for (const Json& parameter : list.at("parameters"))
			if (parameter.at("target").at("type") == "strip" &&
				isSurroundPan(parameter.at("target").at("parameter").get<uint32_t>()))
				++count;
		return count;
	};
	const auto panParameters = [&]
	{
		int count = 0;
		const Json list = run(client, "parameter.list", {{"channel", channel}});
		for (const Json& parameter : list.at("parameters"))
			if (parameter.at("target").at("type") == "pan")
				++count;
		return count;
	};
	CHECK(surroundParameters() == 0);
	CHECK(panParameters() == 1);
	run(client, "channel.set", {{"channel", channel}, {"channelPanner", "panner"}});
	CHECK(surroundParameters() == 16); // its settings, the scale controls, the tilts and Elevation (pp. 816-820)
	CHECK(panParameters() == 1);

	// The choice is one undo step and refused under another name.
	run(client, "channel.set", {{"channel", channel}, {"channelPanner", "converter"}});
	run(client, "history.undo");
	CHECK(channelOf(client, channel).at("channelPanner") == "panner");
	CHECK_THAT(reject(client, "channel.set", {{"channel", channel}, {"channelPanner", "surround"}}),
		ContainsSubstring("channelPanner"));
	// A VCA has no pan to choose a panner for, and a MIDI channel none either: each is told its kind.
	const ObjectId vca = run(client, "track.add", {{"type", "vca"}}).at("channel").at("id").get<ObjectId>();
	CHECK_THAT(reject(client, "channel.set", {{"channel", vca}, {"channelPanner", "panner"}}),
		ContainsSubstring("a VCA channel has no pan"));
	const ObjectId midi = run(client, "track.add", {{"type", "midi"}}).at("channel").at("id").get<ObjectId>();
	CHECK_THAT(reject(client, "channel.set", {{"channel", midi}, {"channelPanner", "panner"}}),
		ContainsSubstring("a MIDI channel has no volume or pan"));

	// The choice is saved with the channel and loaded again.
	run(client, "channel.set", {{"channel", channel}, {"channelPanner", "converter"}});
	const gnubase::test::TempDir dir;
	const std::string file = (dir.path() / "converter.dawproject").u8string();
	run(client, "project.save", {{"path", file}, {"embedMedia", false}});
	run(client, "channel.set", {{"channel", channel}, {"channelPanner", "panner"}});
	run(client, "project.load", {{"path", file}});
	CHECK(channelOf(client, channel).at("channelPanner") == "converter");
	CHECK(channelOf(client, channel).at("converter").at("gain").get<double>() == Approx(-6.0));
}
