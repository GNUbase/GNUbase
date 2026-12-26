// SPDX-License-Identifier: GPL-3.0-or-later
// 3D and Ambisonics formats and the surround panner (#188, #190, docs/features/surround.md).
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
#include <cmath>
#include <map>
#include <string>
#include <utility>
#include <vector>

using namespace gnubase::engine;
using Catch::Approx;
using Catch::Matchers::ContainsSubstring;

namespace
{
	const double g_minus3 = std::sqrt(0.5);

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
			set({{"input", input.at("bus").at("id")}, {"output", bus}, {"monitor", true}});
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
	// The second order's R, S, T, U, V map to ACN 6, 7, 5, 8, 4 and are scaled to maxN.
	ambisonicsFuMaGains(2, false, toFuMa);
	CHECK(toFuMa[4][6] == Approx(2.0 / std::sqrt(3.0)).margin(1e-6)); // R
	CHECK(toFuMa[5][7] == Approx(2.0 / std::sqrt(3.0)).margin(1e-6)); // S
	CHECK(toFuMa[6][5] == Approx(2.0 / std::sqrt(3.0)).margin(1e-6)); // T
	CHECK(toFuMa[7][8] == Approx(2.0 / std::sqrt(3.0)).margin(1e-6)); // U
	CHECK(toFuMa[8][4] == Approx(2.0 / std::sqrt(3.0)).margin(1e-6)); // V
	CHECK(toFuMa[4][6] * toAmbiX[6][4] == 0.0); // the first order's matrix has no second-order gains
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
	Room room("5.1", "stereo");
	room.set({{"pan", 0.7}, {"panBypass", true}, {"surround", {{"front", -1.0}, {"width", 0.0}, {"lfe", 100.0}}}});
	run(room.client, "audio.render", {{"frames", 3000}});
	checkLevels(room.levels(6, 500, g_frames), {1.0, 1.0, 0.0, 0.0, 0.0, 0.0});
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
	CHECK(surroundParameters() == 11);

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
	// Front Focus keeps the sector in front and turns the rear speakers down.
	const std::vector<double> focused = render(0.0, 0.0, true, -60.0);
	CHECK(focused[2] == Approx(neutral[2]).margin(2e-3));
	CHECK(focused[4] < 0.005);
	CHECK(focused[5] < 0.005);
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

	const ObjectId group = decodedGroup(room);
	const Json groupParameters = run(room.client, "parameter.list", {{"channel", group}}).at("parameters");
	const std::vector<std::string> ambisonics = names(groupParameters);
	CHECK(std::count(ambisonics.begin(), ambisonics.end(), std::string("Rear-Front Pan")) == 0);
	for (const char* expected : {"Flip L/R", "Flip F/B", "Flip T/B", "LFE", "Output", "Front Focus", "Off-Focus",
			 "Size", "Follow Head", "Azimuth", "Elevation"})
		CHECK(std::count(ambisonics.begin(), ambisonics.end(), std::string(expected)) == 1);
}

TEST_CASE("the Ambisonics decoder's settings are undone and saved", "[integration]")
{
	Room room("5.1");
	const ObjectId group = decodedGroup(room);
	setDecoder(room, group, {{"decoderFlipLeftRight", true}, {"decoderOutput", -3.0}, {"decoderFrontFocus", true}});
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
	run(room.client, "history.undo");
	const Json undone = groupJson();
	CHECK(undone.at("surround").at("decoderFlipLeftRight") == false);
	CHECK(undone.at("surround").at("decoderOutput") == 0.0);
	CHECK(undone.at("surround").at("decoderFrontFocus") == false);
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
