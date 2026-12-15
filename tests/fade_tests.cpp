// SPDX-License-Identifier: GPL-3.0-or-later
// Fades and crossfades (#138): the curves, the commands, and playback that applies them sample by sample.
#include "engine/audio/fades.h"
#include "engine/document/document.h"
#include "engine/engine.h"
#include "testutils/testutils.h"

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <catch2/matchers/catch_matchers_floating_point.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <tuple>
#include <utility>
#include <variant>
#include <vector>

using namespace gnubase::engine;
using Catch::Matchers::ContainsSubstring;
using Catch::Matchers::WithinAbs;

namespace
{
	constexpr double g_pi = 3.14159265358979323846;

	// The curves as the documentation gives them, written out again: gain from 0 to 1 over x from 0 to 1.
	double curve(const std::string& shape, double x)
	{
		x = std::clamp(x, 0.0, 1.0);
		const auto exponential = [](double v) { return (std::exp(3.0 * v) - 1.0) / (std::exp(3.0) - 1.0); };
		if (shape == "exponential")
			return exponential(x);
		if (shape == "logarithmic")
			return 1.0 - exponential(1.0 - x);
		if (shape == "sCurve")
			return (1.0 - std::cos(g_pi * x)) / 2.0;
		if (shape == "equalPower")
			return std::sin(g_pi * x / 2.0);
		return x;
	}

	// A fade in over [start, start + length), a fade out over [end - length, end), at a project sample.
	double fadeIn(const std::string& shape, int64_t at, int64_t start, int64_t length)
	{
		if (at < start)
			return 0.0;
		return curve(shape, static_cast<double>(at - start) / static_cast<double>(length));
	}

	double fadeOut(const std::string& shape, int64_t at, int64_t end, int64_t length)
	{
		if (at >= end)
			return 0.0;
		return curve(shape, static_cast<double>(end - at) / static_cast<double>(length));
	}

	// How far a fade through [start, end) is at a project sample: 0 at start, 1 at end, with its halfway point at
	// splice through the span (0.5 keeps it straight, as a fade without a splice point).
	double splicePosition(int64_t at, int64_t start, int64_t end, double splice)
	{
		if (at <= start)
			return 0.0;
		if (at >= end)
			return 1.0;
		const auto span = static_cast<double>(end - start);
		const double middle = static_cast<double>(start) + (splice * span);
		if (static_cast<double>(at) < middle)
			return 0.5 * static_cast<double>(at - start) / (middle - static_cast<double>(start));
		return 0.5 + (0.5 * (static_cast<double>(at) - middle) / (static_cast<double>(end) - middle));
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
		REQUIRE(!result.ok());
		return result.error;
	}

	ObjectId idOf(const Json& result, const char* kind)
	{
		return result.at(kind).at("id").get<ObjectId>();
	}

	// A clip whose sample at frame f, channel c is value(f, c).
	std::string writeClip(const gnubase::test::TempDir& dir, const std::string& name, int channels, int64_t frames,
		const std::function<float(int64_t, int)>& value)
	{
		gnubase::test::Audio audio;
		audio.channels = channels;
		for (int64_t f = 0; f < frames; ++f)
			for (int c = 0; c < channels; ++c)
				audio.samples.push_back(value(f, c));
		const std::filesystem::path file = dir.path() / (name + ".wav");
		gnubase::test::writeWav(file, audio);
		return file.u8string();
	}

	float one(int64_t /*frame*/, int /*channel*/)
	{
		return 1.0f;
	}

	// Exact in float: (frame + 1) / 65536.
	float ramp(int64_t frame, int /*channel*/ = 0)
	{
		return static_cast<float>(frame + 1) / 65536.0f;
	}

	float sine(double frequency, int64_t frame)
	{
		return static_cast<float>(0.5 * std::sin(2.0 * g_pi * frequency * static_cast<double>(frame) / 48000.0));
	}

	// An engine with a dummy device and linear audio tracks, at 48 kHz.
	class Session
	{
	public:
		explicit Session(int blockSize = 64)
		{
			run(client, "audio.setDevice", {{"blockSize", blockSize}, {"inputChannels", 0}, {"captureSeconds", 5}});
		}

		ObjectId addTrack(int channels = 2)
		{
			return idOf(
				run(client, "track.add", {{"type", "audio"}, {"timeBase", "linear"}, {"channels", channels}}), "track");
		}

		ObjectId addClip(const std::string& path)
		{
			return idOf(run(client, "clip.add", {{"media", idOf(run(client, "media.add", {{"path", path}}), "media")}}),
				"clip");
		}

		ObjectId addEvent(ObjectId track, ObjectId clip, int64_t position, int64_t length, int64_t offset = 0)
		{
			return idOf(
				run(client, "audioEvent.add",
					{{"track", track}, {"clip", clip}, {"position", position}, {"offset", offset}, {"length", length}}),
				"event");
		}

		// Plays frames from position and returns what each output channel got.
		std::vector<std::vector<float>> render(int64_t frames, int64_t position = 0)
		{
			run(client, "transport.locate", {{"position", position}});
			run(client, "transport.play");
			run(client, "audio.render", {{"frames", frames}});
			run(client, "transport.stop");
			std::vector<std::vector<float>> output;
			output.reserve(2);
			for (int channel = 0; channel < 2; ++channel)
				output.push_back(
					run(client, "audio.capture", {{"channel", channel}, {"start", m_rendered}, {"frames", frames}})
						.at("samples")
						.get<std::vector<float>>());
			m_rendered += frames;
			CHECK(run(client, "audio.get").at("playbackDropouts") == 0);
			return output;
		}

		Engine engine;
		Client client{engine};

	private:
		int64_t m_rendered = 0; // the device's capture keeps every render
	};

	// Checks every sample against expected(position), reporting the first wrong one.
	void checkSamples(const std::vector<float>& output, const std::function<double(int64_t)>& expected,
		double tolerance = 1e-6, int64_t first = 0)
	{
		size_t wrong = 0;
		size_t at = 0;
		for (size_t i = 0; i < output.size(); ++i)
			if (std::abs(output[i] - expected(first + static_cast<int64_t>(i))) > tolerance && wrong++ == 0)
				at = i;
		INFO(wrong << " wrong samples, the first at position " << (first + static_cast<int64_t>(at)) << ": "
				   << output[at] << " instead of " << expected(first + static_cast<int64_t>(at)));
		CHECK(wrong == 0);
	}

	gnubase::test::Audio mono(const std::vector<float>& samples)
	{
		gnubase::test::Audio audio;
		audio.channels = 1;
		audio.samples = samples;
		return audio;
	}
}

TEST_CASE("fade curves rise from 0 to 1 with the documented shapes", "[unit]")
{
	const std::vector<std::pair<FadeShape, std::string>> shapes = {{FadeShape::Linear, "linear"},
		{FadeShape::Exponential, "exponential"}, {FadeShape::Logarithmic, "logarithmic"}, {FadeShape::SCurve, "sCurve"},
		{FadeShape::EqualPower, "equalPower"}};
	for (const auto& [shape, name] : shapes)
	{
		INFO(name);
		CHECK(fadeGain(shape, 0.0) == 0.0);
		CHECK_THAT(fadeGain(shape, 1.0), WithinAbs(1.0, 1e-15));
		CHECK(fadeGain(shape, -1.0) == 0.0);
		CHECK_THAT(fadeGain(shape, 2.0), WithinAbs(1.0, 1e-15));
		double previous = 0.0;
		for (int i = 1; i <= 1000; ++i)
		{
			const double x = i / 1000.0;
			const double gain = fadeGain(shape, x);
			REQUIRE(gain > previous);
			REQUIRE_THAT(gain, WithinAbs(curve(name, x), 1e-12));
			previous = gain;
		}
	}
	// Half way: linear and sCurve -6 dB, equal power -3 dB, exponential about -15 dB, logarithmic about -1.7 dB.
	CHECK(fadeGain(FadeShape::Linear, 0.5) == 0.5);
	CHECK_THAT(fadeGain(FadeShape::SCurve, 0.5), WithinAbs(0.5, 1e-15));
	CHECK_THAT(fadeGain(FadeShape::EqualPower, 0.5), WithinAbs(std::sqrt(0.5), 1e-15));
	CHECK_THAT(20.0 * std::log10(fadeGain(FadeShape::Exponential, 0.5)), WithinAbs(-14.78, 0.01));
	CHECK_THAT(20.0 * std::log10(fadeGain(FadeShape::Logarithmic, 0.5)), WithinAbs(-1.75, 0.01));
}

TEST_CASE("mirrored fade shapes add up to 1, and equal power fades keep the power at 1", "[unit]")
{
	for (const FadeShape shape : {FadeShape::Linear, FadeShape::Exponential, FadeShape::Logarithmic, FadeShape::SCurve})
	{
		FadeShape mirror = FadeShape::EqualPower;
		REQUIRE(mirrorShape(shape, mirror));
		for (int i = 0; i <= 100; ++i)
		{
			// A fade in at x and the mirrored fade out at the same moment, whose own progress is 1 - x.
			const double x = i / 100.0;
			CHECK_THAT(fadeGain(shape, x) + fadeGain(mirror, 1.0 - x), WithinAbs(1.0, 1e-12));
		}
	}
	FadeShape mirror = FadeShape::Linear;
	// Not CHECK_FALSE: Catch2's ContinueOnFailure | FalseTest trips clang-analyzer's EnumCastOutOfRange check
	CHECK(!mirrorShape(FadeShape::EqualPower, mirror));
	for (int i = 0; i <= 100; ++i)
	{
		const double x = i / 100.0;
		const double in = fadeGain(FadeShape::EqualPower, x);
		const double out = fadeGain(FadeShape::EqualPower, 1.0 - x);
		CHECK_THAT((in * in) + (out * out), WithinAbs(1.0, 1e-12));
	}
}

TEST_CASE("fades drawn with points go through them as their interpolation draws them", "[unit]")
{
	Fade fade = shapedFade(FadeShape::SCurve);
	fade.points = {{0.25, 0.6}, {0.5, 0.6}, {0.75, 0.9}};
	for (const FadeInterpolation interpolation :
		{FadeInterpolation::Spline, FadeInterpolation::DampedSpline, FadeInterpolation::Linear})
	{
		INFO(static_cast<int>(interpolation));
		fade.interpolation = interpolation;
		// From silence through every point to full volume; the shape doesn't count.
		CHECK(fadeGain(fade, 0.0) == 0.0);
		CHECK(fadeGain(fade, -1.0) == 0.0);
		CHECK_THAT(fadeGain(fade, 1.0), WithinAbs(1.0, 1e-15));
		CHECK_THAT(fadeGain(fade, 2.0), WithinAbs(1.0, 1e-15));
		for (const FadePoint& point : fade.points)
			CHECK_THAT(fadeGain(fade, point.position), WithinAbs(point.gain, 1e-12));
		// The mirrored points make the fade out that adds up to 1 with it over the same range.
		Fade mirror = fade;
		mirror.points = mirroredPoints(fade.points);
		REQUIRE(validFadePoints(mirror.points));
		for (int i = 0; i <= 1000; ++i)
		{
			const double x = i / 1000.0;
			const double gain = fadeGain(fade, x);
			REQUIRE(gain >= 0.0);
			REQUIRE(gain <= 1.0);
			REQUIRE_THAT(gain + fadeGain(mirror, 1.0 - x), WithinAbs(1.0, 1e-12));
		}
	}
	// Linear: straight lines from point to point.
	fade.interpolation = FadeInterpolation::Linear;
	CHECK_THAT(fadeGain(fade, 0.125), WithinAbs(0.3, 1e-12));
	CHECK_THAT(fadeGain(fade, 0.375), WithinAbs(0.6, 1e-12));
	CHECK_THAT(fadeGain(fade, 0.875), WithinAbs(0.95, 1e-12));
	// Between the two points at 0.6 the spline swings above them; the damped spline stays level.
	fade.interpolation = FadeInterpolation::Spline;
	CHECK(fadeGain(fade, 0.4) > 0.6);
	fade.interpolation = FadeInterpolation::DampedSpline;
	for (int i = 0; i <= 100; ++i)
		CHECK_THAT(fadeGain(fade, 0.25 + (0.25 * i / 100.0)), WithinAbs(0.6, 1e-12));
	// The damped spline never falls where its points rise.
	double previous = 0.0;
	for (int i = 1; i <= 1000; ++i)
	{
		const double gain = fadeGain(fade, i / 1000.0);
		REQUIRE(gain >= previous - 1e-12);
		previous = gain;
	}
	// Without points the shape draws the curve.
	fade.points.clear();
	CHECK(fadeGain(fade, 0.3) == fadeGain(FadeShape::SCurve, 0.3));

	CHECK(validFadePoints({}));
	CHECK(!validFadePoints({{0.0, 0.5}}));
	CHECK(!validFadePoints({{1.0, 0.5}}));
	CHECK(!validFadePoints({{0.5, 0.5}, {0.5, 0.6}}));
	CHECK(!validFadePoints({{0.6, 0.5}, {0.5, 0.6}}));
	CHECK(!validFadePoints({{0.5, 1.5}}));
	CHECK(!validFadePoints({{0.5, -0.1}}));
	CHECK(!validFadePoints({{std::nan(""), 0.5}}));
	std::vector<FadePoint> many;
	for (size_t i = 1; i <= g_maxFadePoints + 1; ++i)
		many.push_back({static_cast<double>(i) / static_cast<double>(g_maxFadePoints + 2), 0.5});
	CHECK(!validFadePoints(many));
	many.pop_back();
	CHECK(validFadePoints(many));
}

TEST_CASE("audioEvent.setFades and clip.setFades take curves drawn with points", "[unit]")
{
	const gnubase::test::TempDir dir;
	Session session;
	Client& client = session.client;
	const ObjectId track = session.addTrack();
	const ObjectId clip = session.addClip(writeClip(dir, "one", 1, 10000, one));
	const ObjectId event = session.addEvent(track, clip, 0, 4000);
	const Json points = {{{"position", 0.25}, {"gain", 0.5}}, {{"position", 0.5}, {"gain", 0.75}}};

	const Json drawn = run(client, "audioEvent.setFades",
		{{"event", event}, {"fadeIn", {{"length", 1000}, {"points", points}, {"interpolation", "dampedSpline"}}}})
						   .at("event");
	CHECK(drawn.at("fadeIn") ==
		Json{{"length", 1000}, {"shape", "linear"}, {"points", points}, {"interpolation", "dampedSpline"}});
	// A length alone keeps the points, a shape alone drops them, and points [] go back to the shape.
	CHECK(run(client, "audioEvent.setFades", {{"event", event}, {"fadeIn", {{"length", 800}}}})
			  .at("event")
			  .at("fadeIn") ==
		Json{{"length", 800}, {"shape", "linear"}, {"points", points}, {"interpolation", "dampedSpline"}});
	CHECK(run(client, "audioEvent.setFades", {{"event", event}, {"fadeIn", {{"shape", "sCurve"}}}})
			  .at("event")
			  .at("fadeIn") == Json{{"length", 800}, {"shape", "sCurve"}});
	run(client, "audioEvent.setFades", {{"event", event}, {"fadeOut", {{"points", points}}}});
	// Points alone are an undo step of their own too.
	run(client, "history.undo");
	CHECK(run(client, "project.get").at("audioEvents")[0].at("fadeOut") == Json{{"length", 0}, {"shape", "linear"}});
	run(client, "history.redo");
	CHECK(run(client, "project.get").at("audioEvents")[0].at("fadeOut").at("points") == points);
	CHECK(run(client, "audioEvent.setFades", {{"event", event}, {"fadeOut", {{"points", Json::array()}}}})
			  .at("event")
			  .at("fadeOut") == Json{{"length", 0}, {"shape", "linear"}});

	const auto refused = [&](const Json& fade)
	{
		INFO(fade.dump());
		CHECK_THAT(
			reject(client, "audioEvent.setFades", {{"event", event}, {"fadeIn", fade}}), ContainsSubstring("fadeIn"));
	};
	refused({{"points", {{{"position", 0.0}, {"gain", 0.5}}}}});
	refused({{"points", {{{"position", 0.5}, {"gain", 0.5}}, {{"position", 0.4}, {"gain", 0.6}}}}});
	refused({{"points", {{{"position", 0.5}, {"gain", 1.5}}}}});
	refused({{"interpolation", "cubic"}});
	CHECK(run(client, "project.get").at("audioEvents")[0].at("fadeIn") == Json{{"length", 800}, {"shape", "sCurve"}});

	CHECK(run(client, "clip.setFades", {{"clip", clip}, {"fadeOut", {{"length", 500}, {"points", points}}}})
			  .at("clip")
			  .at("fadeOut") ==
		Json{{"length", 500}, {"shape", "linear"}, {"points", points}, {"interpolation", "spline"}});
	run(client, "history.undo");
	CHECK(run(client, "project.get").at("clips")[0].at("fadeOut") == Json{{"length", 0}, {"shape", "linear"}});
}

TEST_CASE("audio events and clips have fades, which the commands check and undo restores", "[unit]")
{
	const gnubase::test::TempDir dir;
	Session session;
	Client& client = session.client;
	const ObjectId track = session.addTrack();
	const ObjectId clip = session.addClip(writeClip(dir, "one", 1, 10000, one));
	const ObjectId event = session.addEvent(track, clip, 0, 4000);

	const Json added = run(client, "project.get").at("audioEvents")[0];
	CHECK(added.at("fadeIn") == Json{{"length", 0}, {"shape", "linear"}});
	CHECK(added.at("fadeOut") == Json{{"length", 0}, {"shape", "linear"}});
	CHECK(added.at("crossfade").is_null());

	const Json changed = run(client, "audioEvent.setFades",
		{{"event", event}, {"fadeIn", {{"length", 1000}, {"shape", "sCurve"}}}, {"fadeOut", {{"length", 500}}}})
							 .at("event");
	CHECK(changed.at("fadeIn") == Json{{"length", 1000}, {"shape", "sCurve"}});
	CHECK(changed.at("fadeOut") == Json{{"length", 500}, {"shape", "linear"}});
	// What isn't given stays.
	CHECK(run(client, "audioEvent.setFades", {{"event", event}, {"fadeOut", {{"shape", "exponential"}}}})
			  .at("event")
			  .at("fadeIn") == Json{{"length", 1000}, {"shape", "sCurve"}});

	CHECK_THAT(reject(client, "audioEvent.setFades", {{"event", event}, {"fadeIn", {{"length", 3600}}}}),
		ContainsSubstring("fit into the event"));
	CHECK_THAT(reject(client, "audioEvent.setFades", {{"event", event}, {"fadeIn", {{"length", -1}}}}),
		ContainsSubstring("must not be negative"));
	CHECK(!client.call("audioEvent.setFades", {{"event", event}, {"fadeIn", {{"shape", "cubic"}}}}).ok());
	CHECK_THAT(reject(client, "audioEvent.setFades", {{"event", 999}}), ContainsSubstring("no audio event 999"));

	const Json clipFades =
		run(client, "clip.setFades", {{"clip", clip}, {"fadeIn", {{"length", 2000}, {"shape", "equalPower"}}}})
			.at("clip");
	CHECK(clipFades.at("fadeIn") == Json{{"length", 2000}, {"shape", "equalPower"}});
	CHECK_THAT(reject(client, "clip.setFades", {{"clip", clip}, {"fadeOut", {{"length", 9000}}}}),
		ContainsSubstring("fit into the clip"));

	// Each command is an undo step.
	run(client, "history.undo", {{"steps", 2}});
	const Json undone = run(client, "project.get");
	CHECK(undone.at("audioEvents")[0].at("fadeOut") == Json{{"length", 500}, {"shape", "linear"}});
	CHECK(undone.at("clips")[0].at("fadeIn") == Json{{"length", 0}, {"shape", "linear"}});
	run(client, "history.undo");
	CHECK(run(client, "project.get").at("audioEvents")[0] == added);
}

TEST_CASE("crossfades join overlapping events on a track", "[unit]")
{
	const gnubase::test::TempDir dir;
	Session session;
	Client& client = session.client;
	const ObjectId track = session.addTrack();
	const ObjectId other = session.addTrack();
	const ObjectId clip = session.addClip(writeClip(dir, "one", 1, 10000, one));
	const ObjectId a = session.addEvent(track, clip, 0, 3000);
	const ObjectId b = session.addEvent(track, clip, 2000, 3000);
	const ObjectId c = session.addEvent(track, clip, 5000, 1000); // right after b, without overlap
	const ObjectId d = session.addEvent(other, clip, 2500, 1000);

	// The default: symmetric over the whole overlap, equal gain and linear.
	const Json crossfade = run(client, "crossfade.set", {{"from", a}, {"to", b}}).at("event").at("crossfade");
	CHECK(crossfade ==
		Json{{"from", a}, {"mode", "equalGain"}, {"shape", "linear"}, {"outShape", "linear"}, {"length", 0},
			{"outLength", 0}});
	// Equal gain mirrors the fade in; equal power is quarter sines; custom takes both shapes.
	CHECK(run(client, "crossfade.set", {{"from", a}, {"to", b}, {"shape", "exponential"}})
			  .at("event")
			  .at("crossfade")
			  .at("outShape") == "logarithmic");
	const Json power =
		run(client, "crossfade.set", {{"from", a}, {"to", b}, {"mode", "equalPower"}}).at("event").at("crossfade");
	CHECK(power.at("shape") == "equalPower");
	CHECK(power.at("outShape") == "equalPower");
	const Json custom = run(client, "crossfade.set",
		{{"from", a}, {"to", b}, {"mode", "custom"}, {"shape", "sCurve"}, {"outShape", "exponential"}, {"length", 400},
			{"outLength", 1000}})
							.at("event")
							.at("crossfade");
	CHECK(custom ==
		Json{{"from", a}, {"mode", "custom"}, {"shape", "sCurve"}, {"outShape", "exponential"}, {"length", 400},
			{"outLength", 1000}});

	CHECK_THAT(reject(client, "crossfade.set", {{"from", b}, {"to", c}}), ContainsSubstring("must start inside"));
	CHECK_THAT(reject(client, "crossfade.set", {{"from", b}, {"to", a}}), ContainsSubstring("must start inside"));
	CHECK_THAT(reject(client, "crossfade.set", {{"from", a}, {"to", d}}), ContainsSubstring("same track"));
	CHECK_THAT(reject(client, "crossfade.set", {{"from", a}, {"to", a}}), ContainsSubstring("itself"));
	CHECK_THAT(reject(client, "crossfade.set", {{"from", a}, {"to", b}, {"length", 1001}}),
		ContainsSubstring("length must be 0 (the whole overlap) to 1000"));
	CHECK_THAT(
		reject(client, "crossfade.set", {{"from", a}, {"to", b}, {"mode", "equalGain"}, {"shape", "equalPower"}}),
		ContainsSubstring("equal gain"));
	CHECK_THAT(reject(client, "crossfade.set", {{"from", a}, {"to", b}, {"mode", "equalGain"}, {"outShape", "linear"}}),
		ContainsSubstring("outShape"));
	CHECK_THAT(reject(client, "crossfade.set", {{"from", a}, {"to", b}, {"mode", "equalPower"}, {"shape", "linear"}}),
		ContainsSubstring("quarter sines"));

	// Removing either event of a crossfade removes it.
	run(client, "audioEvent.remove", {{"event", a}});
	CHECK(run(client, "project.get").at("audioEvents")[0].at("crossfade").is_null());
	run(client, "history.undo");
	CHECK(run(client, "project.get").at("audioEvents")[1].at("crossfade").at("from") == a);
	run(client, "crossfade.remove", {{"event", a}});
	CHECK(run(client, "project.get").at("audioEvents")[1].at("crossfade").is_null());
	CHECK_THAT(reject(client, "crossfade.remove", {{"event", a}}), ContainsSubstring("has no crossfade"));
}

TEST_CASE("crossfade.set takes curves drawn with points", "[unit]")
{
	const gnubase::test::TempDir dir;
	Session session;
	Client& client = session.client;
	const ObjectId track = session.addTrack();
	const ObjectId clip = session.addClip(writeClip(dir, "one", 1, 10000, one));
	const ObjectId a = session.addEvent(track, clip, 0, 3000);
	const ObjectId b = session.addEvent(track, clip, 2000, 3000);
	const Json points = {{{"position", 0.25}, {"gain", 0.5}}, {{"position", 0.5}, {"gain", 0.75}}};
	const Json mirrored = {{{"position", 0.5}, {"gain", 0.25}}, {{"position", 0.75}, {"gain", 0.5}}};
	const auto crossfadeOf = [&client]() { return run(client, "project.get").at("audioEvents")[1].at("crossfade"); };

	// Equal gain: the fade out mirrors the fade in's points, with its interpolation.
	CHECK(run(client, "crossfade.set",
			  {{"from", a}, {"to", b}, {"mode", "equalGain"}, {"points", points}, {"interpolation", "dampedSpline"}})
			  .at("event")
			  .at("crossfade") ==
		Json{{"from", a}, {"mode", "equalGain"}, {"shape", "linear"}, {"outShape", "linear"}, {"length", 0},
			{"outLength", 0}, {"points", points}, {"interpolation", "dampedSpline"}, {"outPoints", mirrored},
			{"outInterpolation", "dampedSpline"}});
	// A length alone keeps them; a shape drops them.
	CHECK(run(client, "crossfade.set", {{"from", a}, {"to", b}, {"length", 500}})
			  .at("event")
			  .at("crossfade")
			  .at("outPoints") == mirrored);
	CHECK(run(client, "crossfade.set", {{"from", a}, {"to", b}, {"shape", "sCurve"}}).at("event").at("crossfade") ==
		Json{{"from", a}, {"mode", "equalGain"}, {"shape", "sCurve"}, {"outShape", "sCurve"}, {"length", 500},
			{"outLength", 0}});
	run(client, "history.undo");
	CHECK(crossfadeOf().at("points") == points);

	// Custom: each fade has points of its own; points [] go back to the shape.
	const Json custom = run(client, "crossfade.set",
		{{"from", a}, {"to", b}, {"mode", "custom"}, {"points", points}, {"outPoints", points},
			{"outInterpolation", "linear"}})
							.at("event")
							.at("crossfade");
	CHECK(custom.at("points") == points);
	CHECK(custom.at("interpolation") == "dampedSpline"); // kept
	CHECK(custom.at("outPoints") == points);
	CHECK(custom.at("outInterpolation") == "linear");
	CHECK_FALSE(run(client, "crossfade.set", {{"from", a}, {"to", b}, {"outPoints", Json::array()}})
			.at("event")
			.at("crossfade")
			.contains("outPoints"));

	// Equal power has none.
	CHECK_FALSE(run(client, "crossfade.set", {{"from", a}, {"to", b}, {"mode", "equalPower"}})
			.at("event")
			.at("crossfade")
			.contains("points"));
	CHECK_THAT(reject(client, "crossfade.set", {{"from", a}, {"to", b}, {"points", points}}),
		ContainsSubstring("quarter sines"));
	CHECK_THAT(reject(client, "crossfade.set", {{"from", a}, {"to", b}, {"mode", "equalGain"}, {"outPoints", points}}),
		ContainsSubstring("custom"));
	CHECK_THAT(reject(client, "crossfade.set",
				   {{"from", a}, {"to", b}, {"mode", "custom"}, {"outPoints", {{{"position", 1.0}, {"gain", 0.5}}}}}),
		ContainsSubstring("fade out"));
	CHECK_THAT(reject(client, "crossfade.set",
				   {{"from", a}, {"to", b}, {"mode", "custom"}, {"points", {{{"position", 0.5}, {"gain", 2.0}}}}}),
		ContainsSubstring("fade in"));
}

TEST_CASE("crossfade.set takes the splice points of its fade curves", "[unit]")
{
	const gnubase::test::TempDir dir;
	Session session;
	Client& client = session.client;
	const ObjectId track = session.addTrack();
	const ObjectId clip = session.addClip(writeClip(dir, "one", 1, 10000, one));
	const ObjectId a = session.addEvent(track, clip, 0, 3000);
	const ObjectId b = session.addEvent(track, clip, 2000, 3000);
	const auto crossfadeOf = [&client]() { return run(client, "project.get").at("audioEvents")[1].at("crossfade"); };

	// Both splice points are the middle of their curve at first, so the project writes only the ones of their own.
	run(client, "crossfade.set", {{"from", a}, {"to", b}});
	CHECK(!crossfadeOf().contains("splicePoint"));
	CHECK(!crossfadeOf().contains("outSplicePoint"));

	// Where the fade in's and the fade out's curves are halfway (reference manual pp. 390, 392), through the curve
	// from above 0 to below 1. Only a custom crossfade keeps two splice points: equal gain and equal power give the
	// fade out the fade in's (see below).
	const Json changed = run(client, "crossfade.set",
		{{"from", a}, {"to", b}, {"mode", "custom"}, {"splicePoint", 0.25}, {"outSplicePoint", 0.75}})
							 .at("event")
							 .at("crossfade");
	CHECK(changed.at("splicePoint") == 0.25);
	CHECK(changed.at("outSplicePoint") == 0.75);
	CHECK(crossfadeOf().at("splicePoint") == 0.25);
	CHECK(crossfadeOf().at("outSplicePoint") == 0.75);

	// What isn't given stays, and 0.5 goes back to the middle.
	CHECK(run(client, "crossfade.set", {{"from", a}, {"to", b}, {"length", 500}})
			  .at("event")
			  .at("crossfade")
			  .at("splicePoint") == 0.25);
	CHECK(!run(client, "crossfade.set", {{"from", a}, {"to", b}, {"splicePoint", 0.5}, {"outSplicePoint", 0.5}})
			.at("event")
			.at("crossfade")
			.contains("splicePoint"));
	for (const double wrong : {0.0, 1.0, -0.25, 1.5})
		CHECK_THAT(reject(client, "crossfade.set", {{"from", a}, {"to", b}, {"splicePoint", wrong}}),
			ContainsSubstring("splicePoint"));
	CHECK_THAT(reject(client, "crossfade.set", {{"from", a}, {"to", b}, {"outSplicePoint", 1.0}}),
		ContainsSubstring("outSplicePoint"));

	// Each change is an undo step.
	run(client, "history.undo");
	CHECK(crossfadeOf().at("splicePoint") == 0.25);
	CHECK(crossfadeOf().at("outSplicePoint") == 0.75);

	// The project saves them and opens them again.
	run(client, "crossfade.set", {{"from", a}, {"to", b}, {"splicePoint", 0.2}, {"outSplicePoint", 0.8}});
	const std::string file = (dir.path() / "splice.dawproject").u8string();
	run(client, "project.save", {{"path", file}, {"embedMedia", false}});
	run(client, "project.new");
	run(client, "project.load", {{"path", file}});
	CHECK(run(client, "project.get").at("audioEvents")[1].at("crossfade").at("splicePoint") == 0.2);
	CHECK(run(client, "project.get").at("audioEvents")[1].at("crossfade").at("outSplicePoint") == 0.8);
}

TEST_CASE("equal gain and equal power crossfades give the fade out the fade in's splice point", "[unit]")
{
	const gnubase::test::TempDir dir;
	Session session;
	Client& client = session.client;
	const ObjectId track = session.addTrack();
	const ObjectId clip = session.addClip(writeClip(dir, "one", 1, 10000, one));
	const ObjectId a = session.addEvent(track, clip, 0, 3000);
	const ObjectId b = session.addEvent(track, clip, 2000, 3000);
	const auto crossfadeOf = [&client]() { return run(client, "project.get").at("audioEvents")[1].at("crossfade"); };

	// An equal gain crossfade's fade out follows the fade in's curve, so the splice point is the same: their gains add
	// up to 1 only where both are halfway at the same sample.
	const Json gain =
		run(client, "crossfade.set", {{"from", a}, {"to", b}, {"mode", "equalGain"}, {"splicePoint", 0.3}})
			.at("event")
			.at("crossfade");
	CHECK(gain.at("splicePoint") == 0.3);
	CHECK(gain.at("outSplicePoint") == 0.3);
	// So is an equal power one's, whose powers add up to 1 only there.
	const Json power =
		run(client, "crossfade.set", {{"from", a}, {"to", b}, {"mode", "equalPower"}, {"splicePoint", 0.3}})
			.at("event")
			.at("crossfade");
	CHECK(power.at("splicePoint") == 0.3);
	CHECK(power.at("outSplicePoint") == 0.3);

	// A fade-out splice point of its own is refused in both, whether it comes with the fade in's or on its own.
	for (const char* mode : {"equalGain", "equalPower"})
	{
		INFO(mode);
		CHECK_THAT(reject(client, "crossfade.set",
					   {{"from", a}, {"to", b}, {"mode", mode}, {"splicePoint", 0.25}, {"outSplicePoint", 0.75}}),
			ContainsSubstring("outSplicePoint"));
		CHECK_THAT(reject(client, "crossfade.set", {{"from", a}, {"to", b}, {"mode", mode}, {"outSplicePoint", 0.75}}),
			ContainsSubstring("outSplicePoint"));
	}
	// The same value is no change, and not refused.
	CHECK(run(client, "crossfade.set",
			  {{"from", a}, {"to", b}, {"mode", "equalGain"}, {"splicePoint", 0.4}, {"outSplicePoint", 0.4}})
			  .at("event")
			  .at("crossfade")
			  .at("outSplicePoint") == 0.4);

	// A crossfade going from custom to equal gain gives its fade out the fade in's splice point, as its curve does.
	run(client, "crossfade.set",
		{{"from", a}, {"to", b}, {"mode", "custom"}, {"splicePoint", 0.25}, {"outSplicePoint", 0.75}});
	CHECK(run(client, "crossfade.set", {{"from", a}, {"to", b}, {"mode", "equalGain"}})
			  .at("event")
			  .at("crossfade")
			  .at("outSplicePoint") == 0.25);

	// The default crossfade gives its fade out the fade in's splice point in those modes too.
	const ObjectId c = session.addEvent(track, clip, 4000, 3000);
	const ObjectId d = session.addEvent(track, clip, 6000, 3000);
	for (const char* mode : {"equalGain", "equalPower"})
	{
		INFO(mode);
		run(client, "settings.set",
			{{"key", "editing.defaultCrossfade"},
				{"value",
					{{"mode", mode}, {"shape", "linear"}, {"outShape", "linear"}, {"splicePoint", 0.2},
						{"outSplicePoint", 0.8}}}});
		const Json made = run(client, "crossfade.set", {{"from", c}, {"to", d}}).at("event").at("crossfade");
		CHECK(made.at("splicePoint") == 0.2);
		CHECK(made.at("outSplicePoint") == 0.2);
	}
}

TEST_CASE("crossfade.set makes a new crossfade without a mode the default crossfade", "[unit]")
{
	const gnubase::test::TempDir dir;
	Session session;
	Client& client = session.client;
	const ObjectId track = session.addTrack();
	const ObjectId clip = session.addClip(writeClip(dir, "one", 1, 10000, one));
	const ObjectId a = session.addEvent(track, clip, 0, 3000);
	const ObjectId b = session.addEvent(track, clip, 2000, 3000);
	const ObjectId c = session.addEvent(track, clip, 4000, 3000);
	run(client, "settings.set",
		{{"key", "editing.defaultCrossfade"},
			{"value", {{"mode", "custom"}, {"shape", "sCurve"}, {"outShape", "exponential"}}}});

	// New and without a mode: the default crossfade (reference manual p. 391), with the shape given over it.
	CHECK(
		run(client, "crossfade.set", {{"from", a}, {"to", b}, {"shape", "logarithmic"}}).at("event").at("crossfade") ==
		Json{{"from", a}, {"mode", "custom"}, {"shape", "logarithmic"}, {"outShape", "exponential"}, {"length", 0},
			{"outLength", 0}});
	// A mode given is that mode's own, and a crossfade there already keeps what it has.
	CHECK(run(client, "crossfade.set", {{"from", b}, {"to", c}, {"mode", "equalGain"}}).at("event").at("crossfade") ==
		Json{{"from", b}, {"mode", "equalGain"}, {"shape", "linear"}, {"outShape", "linear"}, {"length", 0},
			{"outLength", 0}});
	CHECK(run(client, "crossfade.set", {{"from", b}, {"to", c}, {"length", 100}})
			  .at("event")
			  .at("crossfade")
			  .at("mode") == "equalGain");
}

TEST_CASE("the default crossfade keeps curves drawn with points", "[unit]")
{
	// Reference manual pp. 390-391: As Default keeps the crossfade editor's curves, those drawn with points too.
	const gnubase::test::TempDir dir;
	Session session;
	Client& client = session.client;
	const ObjectId track = session.addTrack();
	const ObjectId clip = session.addClip(writeClip(dir, "one", 1, 20000, one));
	const ObjectId a = session.addEvent(track, clip, 0, 3000);
	const ObjectId b = session.addEvent(track, clip, 2000, 3000);
	const ObjectId c = session.addEvent(track, clip, 4000, 3000);
	const ObjectId d = session.addEvent(track, clip, 6000, 3000);
	const Json points = {{{"position", 0.25}, {"gain", 0.5}}, {{"position", 0.5}, {"gain", 0.75}}};
	const Json mirrored = {{{"position", 0.5}, {"gain", 0.25}}, {{"position", 0.75}, {"gain", 0.5}}};
	const auto setDefault = [&client](Json value)
	{ run(client, "settings.set", {{"key", "editing.defaultCrossfade"}, {"value", std::move(value)}}); };

	// Custom: each fade's own points and interpolation.
	setDefault({{"mode", "custom"}, {"shape", "linear"}, {"outShape", "sCurve"}, {"points", points},
		{"interpolation", "linear"}, {"outPoints", mirrored}, {"length", 0.01}});
	CHECK(run(client, "crossfade.set", {{"from", a}, {"to", b}}).at("event").at("crossfade") ==
		Json{{"from", a}, {"mode", "custom"}, {"shape", "linear"}, {"outShape", "sCurve"}, {"length", 0},
			{"outLength", 0}, {"points", points}, {"interpolation", "linear"}, {"outPoints", mirrored},
			{"outInterpolation", "spline"}});

	// Equal gain: the fade out mirrors the fade in's points, whatever the setting has for it; a shape given drops
	// them.
	setDefault({{"mode", "equalGain"}, {"shape", "linear"}, {"outShape", "linear"}, {"points", points},
		{"interpolation", "dampedSpline"}, {"outPoints", points}});
	run(client, "event.crossfade", {{"events", {b, c}}});
	const Json crossfade = run(client, "project.get").at("audioEvents")[2].at("crossfade");
	CHECK(crossfade.at("points") == points);
	CHECK(crossfade.at("outPoints") == mirrored);
	CHECK(crossfade.at("outInterpolation") == "dampedSpline");
	CHECK_FALSE(run(client, "crossfade.set", {{"from", c}, {"to", d}, {"shape", "sCurve"}})
			.at("event")
			.at("crossfade")
			.contains("points"));

	// Equal power has none.
	run(client, "crossfade.remove", {{"event", d}});
	setDefault({{"mode", "equalPower"}, {"shape", "linear"}, {"outShape", "linear"}, {"points", points}});
	CHECK_FALSE(run(client, "crossfade.set", {{"from", c}, {"to", d}}).at("event").at("crossfade").contains("points"));

	// Points that aren't a curve are refused where the crossfade would get them.
	run(client, "crossfade.remove", {{"event", d}});
	setDefault({{"mode", "custom"}, {"shape", "linear"}, {"outShape", "linear"},
		{"points", {{{"position", 0.5}, {"gain", 2.0}}}}});
	CHECK_THAT(
		reject(client, "crossfade.set", {{"from", c}, {"to", d}}), ContainsSubstring("editing.defaultCrossfade"));
	CHECK_THAT(reject(client, "settings.set",
				   {{"key", "editing.defaultFadeIn"},
					   {"value", {{"shape", "linear"}, {"length", 0.01}, {"interpolation", "wobbly"}}}}),
		ContainsSubstring("interpolation"));
	run(client, "settings.set",
		{{"key", "editing.defaultFadeIn"},
			{"value", {{"shape", "linear"}, {"length", 0.01}, {"points", points}, {"interpolation", "linear"}}}});
}

TEST_CASE("auto fade settings belong to the project or to an audio track", "[unit]")
{
	Session session;
	Client& client = session.client;
	const ObjectId track = session.addTrack();
	const ObjectId midi = idOf(run(client, "track.add", {{"type", "midi"}}), "track");
	const Json defaults = run(client, "project.get").at("autoFades");
	CHECK(defaults ==
		Json{{"fadeIn", false}, {"fadeOut", false}, {"crossfades", false}, {"length", 10.0}, {"fadeInShape", "linear"},
			{"fadeOutShape", "linear"}, {"crossfadeMode", "equalGain"}, {"crossfadeShape", "linear"}});

	const Json project = run(client, "autoFades.set", {{"fadeIn", true}, {"length", 5.0}}).at("autoFades");
	CHECK(project.at("fadeIn") == true);
	CHECK(project.at("length") == 5.0);
	CHECK(run(client, "project.get").at("tracks")[0].at("autoFades").is_null());

	// A track's own settings start from the project's.
	const Json own =
		run(client, "autoFades.set", {{"track", track}, {"crossfades", true}, {"crossfadeMode", "equalPower"}})
			.at("autoFades");
	CHECK(own.at("fadeIn") == true);
	CHECK(own.at("crossfades") == true);
	CHECK(run(client, "project.get").at("tracks")[0].at("autoFades") == own);
	CHECK(run(client, "autoFades.set", {{"track", track}, {"useProject", true}}).at("autoFades") == project);
	CHECK(run(client, "project.get").at("tracks")[0].at("autoFades").is_null());

	CHECK_THAT(reject(client, "autoFades.set", {{"length", 0.5}}), ContainsSubstring("1 to 500 ms"));
	CHECK_THAT(reject(client, "autoFades.set", {{"length", 501.0}}), ContainsSubstring("1 to 500 ms"));
	CHECK_THAT(reject(client, "autoFades.set", {{"crossfadeMode", "custom"}}), ContainsSubstring("equal gain or"));
	CHECK_THAT(reject(client, "autoFades.set", {{"track", midi}, {"fadeIn", true}}), ContainsSubstring("audio tracks"));
	CHECK_THAT(reject(client, "autoFades.set", {{"useProject", true}}), ContainsSubstring("for tracks"));
	CHECK_THAT(reject(client, "autoFades.set", {{"track", track}, {"useProject", true}, {"fadeIn", true}}),
		ContainsSubstring("useProject"));

	// Undo puts the project's settings back and announces them.
	run(client, "history.undo", {{"steps", 2}});
	while (client.poll())
	{
	}
	run(client, "history.undo");
	CHECK(run(client, "project.get").at("autoFades") == defaults);
	bool announced = false;
	while (const auto message = client.poll())
		if (const auto* event = std::get_if<Event>(&*message))
			announced = announced || (event->name == "project.changed" && event->data.at("autoFades") == defaults);
	CHECK(announced);
}

TEST_CASE("fades shape an event's start and end sample by sample, for any block size", "[integration]")
{
	const int blockSize = GENERATE(1, 64, 333);
	const std::string shape = GENERATE("linear", "exponential", "logarithmic", "sCurve", "equalPower");
	INFO("block size " << blockSize << ", " << shape);
	const gnubase::test::TempDir dir;
	Session session(blockSize);
	const ObjectId track = session.addTrack();
	const ObjectId clip = session.addClip(writeClip(dir, "one", 1, 10000, one));
	const ObjectId event = session.addEvent(track, clip, 500, 4000, 2000);
	run(session.client, "audioEvent.setFades",
		{{"event", event}, {"fadeIn", {{"length", 1500}, {"shape", shape}}},
			{"fadeOut", {{"length", 1000}, {"shape", shape}}}});
	run(session.client, "audioEvent.set", {{"event", event}, {"volume", -6.0}});

	const auto output = session.render(5000);
	const double volume = std::pow(10.0, -6.0 / 20.0);
	checkSamples(output[0],
		[&](int64_t at)
		{
			if (at < 500 || at >= 4500)
				return 0.0;
			return volume * fadeIn(shape, at, 500, 1500) * fadeOut(shape, at, 4500, 1000);
		});
	CHECK(output[1] == output[0]);
}

TEST_CASE("equal gain and equal power crossfades keep the gain or the power constant", "[integration]")
{
	const int blockSize = GENERATE(1, 100);
	INFO("block size " << blockSize);
	const gnubase::test::TempDir dir;
	Session session(blockSize);
	const ObjectId track = session.addTrack();
	// The event fading out plays on the left, the one fading in on the right.
	const ObjectId left =
		session.addClip(writeClip(dir, "left", 2, 5000, [](int64_t, int c) { return c == 0 ? 1.0f : 0.0f; }));
	const ObjectId right =
		session.addClip(writeClip(dir, "right", 2, 5000, [](int64_t, int c) { return c == 1 ? 1.0f : 0.0f; }));
	const ObjectId a = session.addEvent(track, left, 0, 3000);
	const ObjectId b = session.addEvent(track, right, 2000, 3000);

	SECTION("equal gain, linear and exponential")
	{
		for (const std::string shape : {"linear", "exponential", "sCurve"})
		{
			INFO(shape);
			run(session.client, "crossfade.set", {{"from", a}, {"to", b}, {"mode", "equalGain"}, {"shape", shape}});
			const auto output = session.render(5000);
			checkSamples(output[1], [&](int64_t at) { return at < 5000 ? fadeIn(shape, at, 2000, 1000) : 0.0; });
			for (size_t i = 0; i < 5000; ++i)
				REQUIRE_THAT(output[0][i] + output[1][i], WithinAbs(1.0, 1e-6));
		}
	}
	SECTION("equal power")
	{
		run(session.client, "crossfade.set", {{"from", a}, {"to", b}, {"mode", "equalPower"}});
		const auto output = session.render(5000);
		checkSamples(output[0], [&](int64_t at) { return fadeOut("equalPower", at, 3000, 1000); });
		checkSamples(output[1], [&](int64_t at) { return at < 5000 ? fadeIn("equalPower", at, 2000, 1000) : 0.0; });
		for (size_t i = 0; i < 5000; ++i)
		{
			const double l = output[0][i];
			const double r = output[1][i];
			REQUIRE_THAT((l * l) + (r * r), WithinAbs(1.0, 1e-6));
		}
	}
	SECTION("asymmetric, with shapes of its own")
	{
		run(session.client, "crossfade.set",
			{{"from", a}, {"to", b}, {"mode", "custom"}, {"shape", "sCurve"}, {"outShape", "logarithmic"},
				{"length", 400}, {"outLength", 700}});
		const auto output = session.render(5000);
		checkSamples(output[0], [&](int64_t at) { return fadeOut("logarithmic", at, 3000, 700); });
		checkSamples(output[1], [&](int64_t at) { return at < 5000 ? fadeIn("sCurve", at, 2000, 400) : 0.0; });
	}
	SECTION("equal gain and custom, drawn with points")
	{
		const Json points = {{{"position", 0.25}, {"gain", 0.5}}, {{"position", 0.5}, {"gain", 0.75}}};
		Fade drawn = shapedFade(FadeShape::Linear);
		drawn.points = {{0.25, 0.5}, {0.5, 0.75}};
		drawn.interpolation = FadeInterpolation::Linear;
		run(session.client, "crossfade.set",
			{{"from", a}, {"to", b}, {"mode", "equalGain"}, {"points", points}, {"interpolation", "linear"}});
		auto output = session.render(5000);
		checkSamples(output[1],
			[&](int64_t at)
			{
				if (at < 2000 || at >= 5000)
					return 0.0;
				return fadeGain(drawn, static_cast<double>(at - 2000) / 1000.0);
			});
		for (size_t i = 0; i < 5000; ++i)
			REQUIRE_THAT(output[0][i] + output[1][i], WithinAbs(1.0, 1e-6));

		// A custom fade out plays its own points backwards.
		run(session.client, "crossfade.set",
			{{"from", a}, {"to", b}, {"mode", "custom"}, {"outPoints", points}, {"outInterpolation", "linear"}});
		output = session.render(5000);
		checkSamples(output[0],
			[&](int64_t at)
			{
				if (at < 2000)
					return 1.0;
				return at < 3000 ? fadeGain(drawn, static_cast<double>(3000 - at) / 1000.0) : 0.0;
			});
	}
	SECTION("the event in front can be the one fading out")
	{
		const ObjectId c = session.addEvent(track, left, 0, 3000); // added after b, so in front of it
		run(session.client, "audioEvent.remove", {{"event", a}});
		run(session.client, "crossfade.set", {{"from", c}, {"to", b}});
		const auto output = session.render(5000);
		checkSamples(output[0], [&](int64_t at) { return fadeOut("linear", at, 3000, 1000); });
		checkSamples(output[1], [&](int64_t at) { return at < 5000 ? fadeIn("linear", at, 2000, 1000) : 0.0; });
	}
}

TEST_CASE("crossfade splice points move where its fades are halfway", "[integration]")
{
	const int blockSize = GENERATE(1, 64, 100);
	INFO("block size " << blockSize);
	const gnubase::test::TempDir dir;
	Session session(blockSize);
	const ObjectId track = session.addTrack();
	// The event fading out plays on the left, the one fading in on the right, over the overlap from 2000 to 3000.
	const ObjectId left =
		session.addClip(writeClip(dir, "left", 2, 5000, [](int64_t, int c) { return c == 0 ? 1.0f : 0.0f; }));
	const ObjectId right =
		session.addClip(writeClip(dir, "right", 2, 5000, [](int64_t, int c) { return c == 1 ? 1.0f : 0.0f; }));
	const ObjectId a = session.addEvent(track, left, 0, 3000);
	const ObjectId b = session.addEvent(track, right, 2000, 3000);
	// The gain of the fade in at a sample, and of the fade out with its mirrored curve.
	const auto fadeInAt = [](const std::string& shape, double splice, int64_t at)
	{ return curve(shape, splicePosition(at, 2000, 3000, splice)); };
	const auto fadeOutAt = [](const std::string& shape, double splice, int64_t at)
	{
		if (at >= 3000)
			return 0.0;
		return curve(shape, 1.0 - splicePosition(at, 2000, 3000, splice));
	};

	SECTION("the same splice point in mirrored curves keeps equal gain at 1")
	{
		for (const auto& shapes : {std::pair<std::string, std::string>{"linear", "linear"}, {"sCurve", "sCurve"},
				 {"exponential", "logarithmic"}, {"logarithmic", "exponential"}})
		{
			const std::string inShape = shapes.first;
			const std::string outShape = shapes.second;
			INFO(inShape << " into " << outShape);
			run(session.client, "crossfade.set",
				{{"from", a}, {"to", b}, {"mode", "custom"}, {"shape", inShape}, {"outShape", outShape},
					{"splicePoint", 0.3}, {"outSplicePoint", 0.3}});
			const auto output = session.render(5000);
			checkSamples(output[0], [&](int64_t at) { return fadeOutAt(outShape, 0.3, at); });
			checkSamples(output[1], [&](int64_t at) { return at < 5000 ? fadeInAt(inShape, 0.3, at) : 0.0; });
			for (size_t i = 0; i < 5000; ++i)
				REQUIRE_THAT(output[0][i] + output[1][i], WithinAbs(1.0, 1e-6));
		}
	}

	SECTION("different splice points make an asymmetric crossfade")
	{
		run(session.client, "crossfade.set",
			{{"from", a}, {"to", b}, {"mode", "custom"}, {"shape", "linear"}, {"outShape", "linear"},
				{"splicePoint", 0.25}, {"outSplicePoint", 0.75}});
		const auto output = session.render(5000);
		checkSamples(output[0], [&](int64_t at) { return fadeOutAt("linear", 0.75, at); });
		checkSamples(output[1], [&](int64_t at) { return at < 5000 ? fadeInAt("linear", 0.25, at) : 0.0; });
		// At the fade in's splice point it is halfway, while the fade out is still beyond its own.
		REQUIRE_THAT(output[1][2250], WithinAbs(0.5, 1e-6));
		REQUIRE_THAT(output[0][2250], WithinAbs(5.0 / 6.0, 1e-6));
		REQUIRE_THAT(output[0][2250] + output[1][2250], WithinAbs(4.0 / 3.0, 1e-6));
	}

	SECTION("an equal gain crossfade adds up to 1 with a splice point off the middle")
	{
		// Its fade out takes the fade in's splice point, as its curve mirrors the fade in's.
		run(session.client, "crossfade.set", {{"from", a}, {"to", b}, {"mode", "equalGain"}, {"splicePoint", 0.3}});
		const auto output = session.render(5000);
		checkSamples(output[0], [&](int64_t at) { return fadeOutAt("linear", 0.3, at); });
		checkSamples(output[1], [&](int64_t at) { return at < 5000 ? fadeInAt("linear", 0.3, at) : 0.0; });
		for (size_t i = 0; i < 5000; ++i)
			REQUIRE_THAT(output[0][i] + output[1][i], WithinAbs(1.0, 1e-6));
	}

	SECTION("an equal power crossfade keeps the power at 1 with a splice point off the middle")
	{
		// Its fade out takes the fade in's splice point too.
		run(session.client, "crossfade.set", {{"from", a}, {"to", b}, {"mode", "equalPower"}, {"splicePoint", 0.3}});
		const auto output = session.render(5000);
		checkSamples(output[0], [&](int64_t at) { return fadeOutAt("equalPower", 0.3, at); });
		checkSamples(output[1], [&](int64_t at) { return at < 5000 ? fadeInAt("equalPower", 0.3, at) : 0.0; });
		for (size_t i = 0; i < 5000; ++i)
			REQUIRE_THAT(output[0][i] * output[0][i] + output[1][i] * output[1][i], WithinAbs(1.0, 1e-6));
	}

	SECTION("a splice point moves where a fade shorter than the overlap is halfway")
	{
		run(session.client, "crossfade.set",
			{{"from", a}, {"to", b}, {"mode", "custom"}, {"shape", "linear"}, {"outShape", "linear"}, {"length", 500},
				{"outLength", 500}, {"splicePoint", 0.25}, {"outSplicePoint", 0.75}});
		const auto output = session.render(5000);
		// The fade in over its 500 frames from the event's start, the fade out over the last 500.
		checkSamples(output[1], [&](int64_t at)
			{ return at < 5000 && at >= 2000 ? curve("linear", splicePosition(at, 2000, 2500, 0.25)) : 0.0; });
		checkSamples(output[0],
			[&](int64_t at)
			{
				if (at < 2000)
					return 1.0;
				if (at >= 3000)
					return 0.0;
				return at < 2500 ? 1.0 : 1.0 - splicePosition(at, 2500, 3000, 0.75);
			});
	}
}

TEST_CASE(
	"audition.start with events plays only those events of the track, with their crossfade curve", "[integration]")
{
	const int blockSize = GENERATE(64, 100);
	INFO("block size " << blockSize);
	const gnubase::test::TempDir dir;
	Session session(blockSize);
	const ObjectId track = session.addTrack();
	// The outgoing event plays 1 on the left channel, the incoming one 1 on the right, so each is recognisable.
	const ObjectId left =
		session.addClip(writeClip(dir, "left", 2, 5000, [](int64_t, int c) { return c == 0 ? 1.0f : 0.0f; }));
	const ObjectId right =
		session.addClip(writeClip(dir, "right", 2, 5000, [](int64_t, int c) { return c == 1 ? 1.0f : 0.0f; }));
	const ObjectId out = session.addEvent(track, left, 0, 3000);
	const ObjectId in = session.addEvent(track, right, 2000, 3000);
	run(session.client, "event.crossfade", {{"events", {out, in}}}); // the default crossfade over the overlap

	// events need a track, must not be empty, and must be audio events of it.
	const ObjectId media = idOf(run(session.client, "media.add", {{"path", writeClip(dir, "m", 1, 10, one)}}), "media");
	CHECK_THAT(reject(session.client, "audition.start", {{"media", media}, {"position", 0}, {"events", {out}}}),
		ContainsSubstring("events require a track"));
	CHECK_THAT(reject(session.client, "audition.start", {{"track", track}, {"position", 0}, {"events", Json::array()}}),
		ContainsSubstring("events"));
	CHECK_THAT(
		reject(session.client, "audition.start", {{"track", track}, {"position", 0}, {"events", {out, in + 100000}}}),
		ContainsSubstring("no audio event"));

	// Auditions the track from 0 to 5000 with only the given events, and returns what each output channel got.
	int64_t rendered = 0;
	const auto auditioned = [&](const Json& events)
	{
		run(session.client, "audition.start", {{"track", track}, {"position", 0}, {"end", 5000}, {"events", events}});
		run(session.client, "audio.render", {{"frames", 5000}});
		run(session.client, "audition.stop");
		std::vector<std::vector<float>> output;
		output.reserve(2);
		for (int channel = 0; channel < 2; ++channel)
			output.push_back(
				run(session.client, "audio.capture", {{"channel", channel}, {"start", rendered}, {"frames", 5000}})
					.at("samples")
					.get<std::vector<float>>());
		rendered += 5000;
		return output;
	};

	// Only the outgoing event: the left channel plays it and fades out over the overlap, the right stays silent.
	const auto onlyOut = auditioned(Json{out});
	checkSamples(onlyOut[0], [](int64_t at) { return at < 2000 ? 1.0 : fadeOut("linear", at, 3000, 1000); });
	checkSamples(onlyOut[1], [](int64_t) { return 0.0; });
	// Only the incoming one: the right channel fades in over the overlap, the left stays silent.
	const auto onlyIn = auditioned(Json{in});
	checkSamples(onlyIn[0], [](int64_t) { return 0.0; });
	checkSamples(onlyIn[1], [](int64_t at) { return at < 2000 ? 0.0 : fadeIn("linear", at, 2000, 1000); });
	// Both: the crossfade itself, each event with its own curve.
	const auto both = auditioned(Json{out, in});
	checkSamples(both[0], [](int64_t at) { return at < 2000 ? 1.0 : fadeOut("linear", at, 3000, 1000); });
	checkSamples(both[1], [](int64_t at) { return at < 2000 ? 0.0 : fadeIn("linear", at, 2000, 1000); });
}

TEST_CASE("a crossfade of a clip with itself plays it seamlessly, also from inside and in cycles", "[integration]")
{
	const int blockSize = GENERATE(1, 64, 100, 333);
	INFO("block size " << blockSize);
	const gnubase::test::TempDir dir;
	Session session(blockSize);
	const ObjectId track = session.addTrack();
	const ObjectId clip = session.addClip(writeClip(dir, "ramp", 1, 5000, ramp));
	// As after splitting an event at 1000 and dragging both ends over the cut: the same frames overlap.
	const ObjectId a = session.addEvent(track, clip, 0, 1100);
	const ObjectId b = session.addEvent(track, clip, 900, 1100, 900);
	run(session.client, "crossfade.set", {{"from", a}, {"to", b}});
	const auto expected = [](int64_t at) { return at < 2000 ? ramp(at) : 0.0; };

	checkSamples(session.render(2500)[0], expected);
	checkSamples(session.render(1000, 1000)[0], expected, 1e-6, 1000);
	// Cycles that play across the crossfade, entering it after each jump.
	// Cycles that jump into and out of the crossfade.
	run(session.client, "transport.set", {{"left", 850}, {"right", 1150}, {"cycle", true}});
	const auto output = session.render(1000, 800);
	std::vector<int64_t> positions;
	for (int64_t at = 800; positions.size() < 1000;)
	{
		positions.push_back(at);
		at = at + 1 == 1150 ? 850 : at + 1;
	}
	for (size_t i = 0; i < positions.size(); ++i)
		REQUIRE_THAT(output[0][i], WithinAbs(ramp(positions[i]), 1e-6));
}

TEST_CASE("auto fades and crossfades apply where events have none of their own", "[integration]")
{
	const gnubase::test::TempDir dir;
	Session session(64);
	Client& client = session.client;
	const ObjectId track = session.addTrack();
	const ObjectId other = session.addTrack();
	const ObjectId left =
		session.addClip(writeClip(dir, "left", 2, 9000, [](int64_t, int c) { return c == 0 ? 1.0f : 0.0f; }));
	const ObjectId right =
		session.addClip(writeClip(dir, "right", 2, 9000, [](int64_t, int c) { return c == 1 ? 1.0f : 0.0f; }));
	constexpr int64_t n = 480; // 10 ms at 48 kHz

	SECTION("auto fades, and an event's own fade instead")
	{
		run(client, "autoFades.set", {{"fadeIn", true}, {"fadeOut", true}, {"fadeOutShape", "sCurve"}});
		const ObjectId event = session.addEvent(track, left, 1000, 3000);
		run(client, "audioEvent.setFades", {{"event", event}, {"fadeIn", {{"length", 200}}}});
		const auto output = session.render(5000);
		checkSamples(output[0], [&](int64_t at)
			{ return at < 4000 ? fadeIn("linear", at, 1000, 200) * fadeOut("sCurve", at, 4000, n) : 0.0; });

		// A track with settings of its own.
		run(client, "autoFades.set", {{"track", track}, {"fadeOut", false}});
		checkSamples(
			session.render(5000)[0], [&](int64_t at) { return at < 4000 ? fadeIn("linear", at, 1000, 200) : 0.0; });
	}
	SECTION("auto crossfades where an event starts on top of another and ends above one")
	{
		run(client, "autoFades.set", {{"track", track}, {"crossfades", true}});
		run(client, "autoFades.set", {{"track", other}, {"crossfades", false}});
		session.addEvent(track, left, 0, 3000);
		session.addEvent(track, right, 2000, 3000); // starts on top of the first
		session.addEvent(track, right, 6000, 3000); // behind the next one
		session.addEvent(track, left, 6500, 1000);  // starts and ends on top of it
		const auto output = session.render(9000);
		checkSamples(output[0],
			[&](int64_t at)
			{
				if (at < 2000)
					return 1.0;
				if (at < 2000 + n)
					return fadeOut("linear", at, 2000 + n, n);
				if (at < 6500)
					return 0.0;
				return at < 7500 ? fadeIn("linear", at, 6500, n) * fadeOut("linear", at, 7500, n) : 0.0;
			});
		checkSamples(output[1],
			[&](int64_t at)
			{
				if (at < 2000)
					return 0.0;
				if (at < 5000)
					return fadeIn("linear", at, 2000, n);
				if (at < 6000)
					return 0.0;
				if (at < 6500)
					return 1.0;
				if (at < 7500)
					return fadeOut("linear", at, 6500 + n, n) + fadeIn("linear", at, 7500 - n, n);
				return 1.0;
			});
	}
}

TEST_CASE("an event fading out plays on behind every event in front of it until its fade ends", "[integration]")
{
	const int blockSize = GENERATE(1, 64, 333);
	INFO("block size " << blockSize);
	const gnubase::test::TempDir dir;
	Session session(blockSize);
	Client& client = session.client;
	const ObjectId track = session.addTrack();
	const ObjectId clip = session.addClip(writeClip(dir, "one", 1, 10000, one));

	SECTION("crossfades into an event that crossfades on into a third one")
	{
		// a fades out under b until 1000, but c takes the front from b at 800.
		const ObjectId a = session.addEvent(track, clip, 0, 1000);
		const ObjectId b = session.addEvent(track, clip, 500, 700);
		const ObjectId c = session.addEvent(track, clip, 800, 1200);
		run(client, "crossfade.set", {{"from", a}, {"to", b}});
		run(client, "crossfade.set", {{"from", b}, {"to", c}});
		const auto output = session.render(2500);
		const auto gainA = [](int64_t at) { return at < 1000 ? fadeOut("linear", at, 1000, 500) : 0.0; };
		const auto gainB = [](int64_t at)
		{ return at >= 500 && at < 1200 ? fadeIn("linear", at, 500, 500) * fadeOut("linear", at, 1200, 400) : 0.0; };
		const auto gainC = [](int64_t at) { return at < 2000 ? fadeIn("linear", at, 800, 400) : 0.0; };
		checkSamples(output[0], [&](int64_t at) { return gainA(at) + gainB(at) + gainC(at); });
		// Where two of them play, their gains add up to 1; where all three do, the third one comes on top of that,
		// rising from 0 and falling back to 0 without a jump.
		for (int64_t at = 0; at < 2000; ++at)
			if (at < 800 || at >= 1000)
				REQUIRE_THAT(output[0][static_cast<size_t>(at)], WithinAbs(1.0, 1e-6));
		for (size_t i = 1; i < 2000; ++i)
			REQUIRE(std::abs(output[0][i] - output[0][i - 1]) < 0.01f);
	}
	SECTION("auto crossfades of events that start within the auto fade length")
	{
		constexpr int64_t n = 480; // 10 ms at 48 kHz
		run(client, "autoFades.set", {{"crossfades", true}});
		session.addEvent(track, clip, 0, 3000);
		session.addEvent(track, clip, 1000, 3000);
		session.addEvent(track, clip, 1200, 3800);
		const auto output = session.render(5500);
		// The first one plays on behind the third one while the second one does, and fades out with it, so the
		// gains add up to 1 throughout.
		checkSamples(output[0],
			[&](int64_t at)
			{
				if (at >= 5000)
					return 0.0;
				const double behindThird = at < 1200 ? 1.0 : fadeOut("linear", at, 1200 + n, n);
				const double x = at < 1000 + n ? fadeOut("linear", at, 1000 + n, n) * behindThird : 0.0;
				const double y = at >= 1000 && at < 1200 + n ? fadeIn("linear", at, 1000, n) * behindThird : 0.0;
				const double z = at >= 1200 ? fadeIn("linear", at, 1200, n) : 0.0;
				return x + y + z;
			});
		for (size_t i = 0; i < 5000; ++i)
			REQUIRE_THAT(output[0][i], WithinAbs(1.0, 1e-6));
	}
}

TEST_CASE("an event on top of a crossfade hides the events it joins", "[integration]")
{
	// A new take over a crossfaded join: where it is in front, the crossfaded events play behind it only as far as
	// its own transitions reach.
	const int blockSize = GENERATE(1, 64, 333);
	INFO("block size " << blockSize);
	const gnubase::test::TempDir dir;
	Session session(blockSize);
	Client& client = session.client;
	const ObjectId track = session.addTrack();
	// Each event plays a clip of its own level, so the output shows which ones play: exact in float.
	const auto level = [&](const std::string& name, float value)
	{ return session.addClip(writeClip(dir, name, 1, 3000, [value](int64_t, int) { return value; })); };
	const ObjectId first = level("first", 0.125f);
	const ObjectId second = level("second", 0.25f);
	const ObjectId take = level("take", 0.5f);
	const ObjectId a = session.addEvent(track, first, 0, 1000);
	const ObjectId b = session.addEvent(track, second, 500, 1500);
	run(client, "crossfade.set", {{"from", a}, {"to", b}});
	// The crossfaded pair alone: the sum of the two where they play together.
	const auto pair = [](int64_t at)
	{
		const double gainA = at < 1000 ? fadeOut("linear", at, 1000, 500) : 0.0;
		const double gainB = at >= 500 && at < 2000 ? fadeIn("linear", at, 500, 500) : 0.0;
		return (0.125 * gainA) + (0.25 * gainB);
	};

	SECTION("without auto crossfades")
	{
		session.addEvent(track, take, 400, 700); // over the whole crossfade
		checkSamples(session.render(2100)[0], [&](int64_t at) { return at >= 400 && at < 1100 ? 0.5 : pair(at); });
	}
	SECTION("with auto crossfades, over the whole crossfade")
	{
		constexpr int64_t n = 48; // 1 ms at 48 kHz
		run(client, "autoFades.set", {{"track", track}, {"crossfades", true}, {"length", 1.0}});
		session.addEvent(track, take, 400, 700);
		// The take crossfades with the first event where it starts and with the second one where it ends; neither
		// plays under it in between.
		checkSamples(session.render(2100)[0],
			[&](int64_t at)
			{
				if (at < 400 || at >= 1100)
					return pair(at);
				const double gainTake = fadeIn("linear", at, 400, n) * fadeOut("linear", at, 1100, n);
				const double gainA = at < 400 + n ? fadeOut("linear", at, 400 + n, n) : 0.0;
				const double gainB = at >= 1100 - n ? fadeIn("linear", at, 1100 - n, n) : 0.0;
				return (0.5 * gainTake) + (0.125 * gainA) + (0.25 * gainB);
			});
	}
	SECTION("with auto crossfades, inside the crossfade")
	{
		constexpr int64_t n = 48;
		run(client, "autoFades.set", {{"track", track}, {"crossfades", true}, {"length", 1.0}});
		session.addEvent(track, take, 600, 300);
		// Both crossfaded events fade out under the take where it starts, stay silent, and fade in again where it
		// ends, so nothing jumps.
		const auto output = session.render(2100);
		checkSamples(output[0],
			[&](int64_t at)
			{
				if (at < 600 || at >= 900)
					return pair(at);
				const double gainTake = fadeIn("linear", at, 600, n) * fadeOut("linear", at, 900, n);
				double behind = 0.0;
				if (at < 600 + n)
					behind = fadeOut("linear", at, 600 + n, n);
				else if (at >= 900 - n)
					behind = fadeIn("linear", at, 900 - n, n);
				return (0.5 * gainTake) + (pair(at) * behind);
			});
		for (size_t i = 1; i < 2000; ++i)
			REQUIRE(std::abs(output[0][i] - output[0][i - 1]) < 0.02f);
	}
}

TEST_CASE("an event's own fade where it starts or ends on top of another is the auto crossfade's", "[integration]")
{
	// Auto fades don't stack with an event's own fades: where an event has a fade of its own, it replaces the auto
	// fade or the auto crossfade's fade at that end, and the event behind fades with its mirror image.
	const gnubase::test::TempDir dir;
	Session session(64);
	Client& client = session.client;
	const ObjectId track = session.addTrack();
	const ObjectId left =
		session.addClip(writeClip(dir, "left", 2, 9000, [](int64_t, int c) { return c == 0 ? 1.0f : 0.0f; }));
	const ObjectId right =
		session.addClip(writeClip(dir, "right", 2, 9000, [](int64_t, int c) { return c == 1 ? 1.0f : 0.0f; }));
	run(client, "autoFades.set", {{"crossfades", true}, {"crossfadeMode", "equalPower"}});
	session.addEvent(track, left, 0, 3000);
	const ObjectId starts = session.addEvent(track, right, 1000, 2500); // a long fade in on top of the first
	run(client, "audioEvent.setFades", {{"event", starts}, {"fadeIn", {{"length", 1000}, {"shape", "exponential"}}}});
	session.addEvent(track, right, 5000, 4000);
	const ObjectId ends = session.addEvent(track, left, 6000, 1000); // ends on top of the one before, fading out
	run(client, "audioEvent.setFades", {{"event", ends}, {"fadeOut", {{"length", 300}, {"shape", "sCurve"}}}});
	const auto output = session.render(9000);
	checkSamples(output[0],
		[&](int64_t at)
		{
			if (at < 1000)
				return 1.0;
			if (at < 3000)
				return fadeOut("logarithmic", at, 2000, 1000);
			if (at < 6000 || at >= 7000)
				return 0.0;
			return fadeIn("equalPower", at, 6000, 480) * fadeOut("sCurve", at, 7000, 300);
		});
	checkSamples(output[1],
		[&](int64_t at)
		{
			if (at < 1000)
				return 0.0;
			if (at < 3500)
				return fadeIn("exponential", at, 1000, 1000);
			if (at < 5000)
				return 0.0;
			if (at < 6000)
				return 1.0;
			if (at < 6700)
				return fadeOut("equalPower", at, 6000 + 480, 480);
			return at < 7000 ? fadeIn("sCurve", at, 6700, 300) : 1.0;
		});
}

TEST_CASE(
	"fades drawn with points play their curves, and the event behind a crossfade the mirror image", "[integration]")
{
	const int blockSize = GENERATE(1, 64);
	INFO("block size " << blockSize);
	const gnubase::test::TempDir dir;
	Session session(blockSize);
	Client& client = session.client;
	const ObjectId track = session.addTrack();
	const ObjectId left =
		session.addClip(writeClip(dir, "left", 2, 9000, [](int64_t, int c) { return c == 0 ? 1.0f : 0.0f; }));
	const ObjectId right =
		session.addClip(writeClip(dir, "right", 2, 9000, [](int64_t, int c) { return c == 1 ? 1.0f : 0.0f; }));
	Fade in;
	in.points = {{0.3, 0.1}, {0.6, 0.8}};
	in.interpolation = FadeInterpolation::Spline;
	Fade out;
	out.points = {{0.5, 0.2}};
	out.interpolation = FadeInterpolation::Linear;
	const Json inPoints = {{{"position", 0.3}, {"gain", 0.1}}, {{"position", 0.6}, {"gain", 0.8}}};
	// An event with fades of its own, and one that starts on top of it with a fade in drawn with points: with auto
	// crossfades on, the first one fades out behind it with the mirror image.
	const ObjectId first = session.addEvent(track, left, 0, 3000);
	run(client, "audioEvent.setFades", {{"event", first}, {"fadeIn", {{"length", 1000}, {"points", inPoints}}}});
	run(client, "autoFades.set", {{"crossfades", true}});
	const ObjectId second = session.addEvent(track, right, 2000, 3000);
	run(client, "audioEvent.setFades", {{"event", second}, {"fadeIn", {{"length", 800}, {"points", inPoints}}}});
	Fade mirror = in;
	mirror.points = mirroredPoints(in.points);
	const auto gainIn = [](const Fade& fade, int64_t at, int64_t start, int64_t length)
	{ return at < start ? 0.0 : fadeGain(fade, static_cast<double>(at - start) / static_cast<double>(length)); };
	const auto gainOut = [](const Fade& fade, int64_t at, int64_t end, int64_t length)
	{ return at >= end ? 0.0 : fadeGain(fade, static_cast<double>(end - at) / static_cast<double>(length)); };

	const auto output = session.render(5000);
	checkSamples(output[0],
		[&](int64_t at)
		{
			if (at >= 3000)
				return 0.0;
			// The event behind fades out with the mirror image of the fade in over it, not with its own fade out.
			const double behind = at < 2000 ? 1.0 : gainOut(mirror, at, 2800, 800);
			return gainIn(in, at, 0, 1000) * behind;
		});
	checkSamples(output[1], [&](int64_t at) { return gainIn(in, at, 2000, 800); });
	// On its own the first event's fade out plays its points.
	run(client, "audioEvent.remove", {{"event", second}});
	run(client, "audioEvent.setFades",
		{{"event", first},
			{"fadeOut",
				{{"length", 600}, {"points", {{{"position", 0.5}, {"gain", 0.2}}}}, {"interpolation", "linear"}}}});
	const auto alone = session.render(3000);
	checkSamples(alone[0], [&](int64_t at) { return gainIn(in, at, 0, 1000) * gainOut(out, at, 3000, 600); });
}

TEST_CASE("renders are bit for bit the same for every block size where several events play at once", "[integration]")
{
	// The layers of a track add up in a fixed order, so the float sums don't depend on where blocks start.
	const auto render = [](int blockSize)
	{
		const gnubase::test::TempDir dir;
		Session session(blockSize);
		Client& client = session.client;
		const ObjectId track = session.addTrack();
		const ObjectId low =
			session.addClip(writeClip(dir, "low", 1, 30000, [](int64_t f, int) { return sine(331.0, f); }));
		const ObjectId high =
			session.addClip(writeClip(dir, "high", 1, 30000, [](int64_t f, int) { return sine(557.0, f) * 0.7f; }));
		// Crossfades into an event that crossfades on.
		const ObjectId a = session.addEvent(track, low, 0, 3000);
		const ObjectId b = session.addEvent(track, high, 1000, 2600, 100);
		const ObjectId c = session.addEvent(track, low, 2000, 3000, 1234);
		run(client, "crossfade.set", {{"from", a}, {"to", b}, {"mode", "equalPower"}});
		run(client, "crossfade.set", {{"from", b}, {"to", c}, {"mode", "custom"}, {"shape", "sCurve"}});
		// Events that each start on top of the one before within the auto crossfade length, so that up to four
		// play at once.
		run(client, "autoFades.set", {{"track", track}, {"crossfades", true}, {"length", 100.0}});
		for (int64_t i = 0; i < 4; ++i)
			session.addEvent(track, i % 2 == 0 ? low : high, 6000 + (1000 * i), 14000 - (1000 * i), 10 * i);
		return session.render(21000)[0];
	};
	const std::vector<float> reference = render(1);
	for (const int blockSize : {7, 64, 100, 333, 1024})
	{
		INFO("block size " << blockSize);
		const std::vector<float> output = render(blockSize);
		REQUIRE(output.size() == reference.size());
		size_t different = 0;
		for (size_t i = 0; i < output.size(); ++i)
			different += output[i] != reference[i] ? 1 : 0;
		CHECK(different == 0);
	}
}

TEST_CASE("clip fades apply to every event of the clip, at the clip's start and end", "[integration]")
{
	const gnubase::test::TempDir dir;
	Session session(64);
	const ObjectId track = session.addTrack();
	const ObjectId clip = session.addClip(writeClip(dir, "one", 1, 4000, one));
	// The fade in is drawn with points, so playback has to hand on the clip's whole fade, not just its shape.
	Fade in;
	in.points = {{0.3, 0.1}, {0.6, 0.8}};
	in.interpolation = FadeInterpolation::DampedSpline;
	const Json inPoints = {{{"position", 0.3}, {"gain", 0.1}}, {{"position", 0.6}, {"gain", 0.8}}};
	run(session.client, "clip.setFades",
		{{"clip", clip}, {"fadeIn", {{"length", 1000}, {"points", inPoints}, {"interpolation", "dampedSpline"}}},
			{"fadeOut", {{"length", 800}, {"shape", "equalPower"}}}});
	session.addEvent(track, clip, 0, 2000);
	session.addEvent(track, clip, 5000, 3500, 500); // from clip frame 500 to the clip's end
	const auto gainIn = [&in](int64_t at, int64_t start)
	{ return at < start ? 0.0 : fadeGain(in, static_cast<double>(at - start) / 1000.0); };
	const auto output = session.render(9000);
	checkSamples(output[0],
		[&](int64_t at)
		{
			if (at < 2000)
				return gainIn(at, 0);
			if (at < 5000 || at >= 8500)
				return 0.0;
			return gainIn(at, 4500) * fadeOut("equalPower", at, 8500, 800);
		});
}

TEST_CASE("a render of every fade shape matches its golden file", "[integration]")
{
	const gnubase::test::TempDir dir;
	Session session(256);
	const ObjectId track = session.addTrack();
	const ObjectId clip =
		session.addClip(writeClip(dir, "sine", 1, 48000, [](int64_t f, int) { return sine(441.0, f); }));
	int64_t position = 0;
	for (const std::string shape : {"linear", "exponential", "logarithmic", "sCurve", "equalPower"})
	{
		const ObjectId event = session.addEvent(track, clip, position, 6000, position);
		run(session.client, "audioEvent.setFades",
			{{"event", event}, {"fadeIn", {{"length", 2500}, {"shape", shape}}},
				{"fadeOut", {{"length", 2500}, {"shape", shape}}}});
		position += 7000;
	}
	const auto output = session.render(position);
	const gnubase::test::AudioDiff diff = gnubase::test::compareWithGolden("fade-shapes", mono(output[0]), 1e-6f);
	INFO(diff.report);
	CHECK(diff.equal);
}

TEST_CASE("an audio part that cuts an event's fades plays them on up to its edges", "[integration]")
{
	const gnubase::test::TempDir dir;
	Session session(64);
	const ObjectId track = session.addTrack();
	const ObjectId constant = session.addClip(writeClip(dir, "one", 1, 10000, one));
	const ObjectId sine441 =
		session.addClip(writeClip(dir, "sine", 1, 48000, [](int64_t f, int) { return sine(441.0, f); }));
	// Events from 1000 to 7000 and from 9000 to 15000, with long fades that their parts cut: from 3000 to 5500 and
	// from 11000 to 13500.
	for (const auto& [clip, position] : {std::pair{constant, int64_t{1000}}, std::pair{sine441, int64_t{9000}}})
	{
		const ObjectId event = session.addEvent(track, clip, position, 6000);
		run(session.client, "audioEvent.setFades",
			{{"event", event}, {"fadeIn", {{"length", 3500}, {"shape", "linear"}}},
				{"fadeOut", {{"length", 2500}, {"shape", "sCurve"}}}});
		const Json part = run(session.client, "event.toPart", {{"events", {event}}}).at("events").at(0);
		run(session.client, "event.resize", {{"events", {part}}, {"edge", "start"}, {"delta", 2000}});
		run(session.client, "event.resize", {{"events", {part}}, {"edge", "end"}, {"delta", -1500}});
	}
	// Parts inside a fade, which they cut at both ends: from 19000 to 20000 of an event from 17000 to 23000 with a fade
	// in, and from 27000 to 28000 of one from 25000 to 31000 with a fade out. The fades keep the whole events'
	// curves, from 17000 to 21500 and from 26500 to 31000.
	for (const auto& [position, in] : {std::pair{int64_t{17000}, true}, std::pair{int64_t{25000}, false}})
	{
		const ObjectId event = session.addEvent(track, constant, position, 6000);
		run(session.client, "audioEvent.setFades",
			{{"event", event}, {in ? "fadeIn" : "fadeOut", {{"length", 4500}, {"shape", in ? "linear" : "sCurve"}}}});
		const Json part = run(session.client, "event.toPart", {{"events", {event}}}).at("events").at(0);
		run(session.client, "event.resize", {{"events", {part}}, {"edge", "start"}, {"delta", 2000}});
		run(session.client, "event.resize", {{"events", {part}}, {"edge", "end"}, {"delta", -3000}});
	}
	const auto output = session.render(32000);
	const std::vector<float> first(output[0].begin(), output[0].begin() + 8000);
	checkSamples(first,
		[](int64_t at)
		{
			if (at < 3000 || at >= 5500)
				return 0.0;
			return fadeIn("linear", at, 1000, 3500) * fadeOut("sCurve", at, 7000, 2500);
		});
	const gnubase::test::AudioDiff diff = gnubase::test::compareWithGolden(
		"fades-cut-by-part", mono(std::vector<float>(output[0].begin() + 8000, output[0].begin() + 16000)), 1e-6f);
	INFO(diff.report);
	CHECK(diff.equal);
	const std::vector<float> inside(output[0].begin() + 16000, output[0].end());
	checkSamples(
		inside,
		[](int64_t at)
		{
			if (at >= 19000 && at < 20000)
				return fadeIn("linear", at, 17000, 4500);
			if (at >= 27000 && at < 28000)
				return fadeOut("sCurve", at, 31000, 4500);
			return 0.0;
		},
		1e-6, 16000);
}

TEST_CASE("a render of equal power crossfades matches its golden file", "[integration]")
{
	const gnubase::test::TempDir dir;
	Session session(256);
	const ObjectId track = session.addTrack();
	const ObjectId low =
		session.addClip(writeClip(dir, "low", 1, 48000, [](int64_t f, int) { return sine(330.0, f); }));
	const ObjectId high =
		session.addClip(writeClip(dir, "high", 1, 48000, [](int64_t f, int) { return sine(550.0, f); }));
	const ObjectId a = session.addEvent(track, low, 0, 12000);
	const ObjectId b = session.addEvent(track, high, 8000, 12000);
	const ObjectId c = session.addEvent(track, low, 19000, 6000, 3000);
	run(session.client, "crossfade.set", {{"from", a}, {"to", b}, {"mode", "equalPower"}});
	run(session.client, "crossfade.set", {{"from", b}, {"to", c}, {"mode", "equalPower"}});
	const auto output = session.render(26000);
	const gnubase::test::AudioDiff diff =
		gnubase::test::compareWithGolden("crossfade-equal-power", mono(output[0]), 1e-6f);
	INFO(diff.report);
	CHECK(diff.equal);
}

namespace
{
	// An audio event as project.get has it.
	Json eventOf(Client& client, ObjectId id)
	{
		const Json project = run(client, "project.get");
		for (const Json& event : project.at("audioEvents"))
			if (event.at("id") == id)
				return event;
		FAIL("no audio event " << id);
	}

	// Its fade in's and fade out's lengths.
	std::pair<int64_t, int64_t> fadeLengths(Client& client, ObjectId id)
	{
		const Json event = eventOf(client, id);
		return {event.at("fadeIn").at("length").get<int64_t>(), event.at("fadeOut").at("length").get<int64_t>()};
	}

	ObjectId crossfadeFrom(Client& client, ObjectId id)
	{
		const Json crossfade = eventOf(client, id).at("crossfade");
		return crossfade.is_null() ? 0 : crossfade.at("from").get<ObjectId>();
	}

	using Lengths = std::pair<int64_t, int64_t>;
}

TEST_CASE("range.fades fades events in to or out from a range's edges, and adjusts both to it", "[unit]")
{
	const gnubase::test::TempDir dir;
	Session session;
	Client& client = session.client;
	const ObjectId track = session.addTrack();
	const ObjectId other = session.addTrack();
	const ObjectId clip = session.addClip(writeClip(dir, "one", 1, 20000, one));
	const ObjectId a = session.addEvent(track, clip, 1000, 4000); // 1000 to 5000
	const ObjectId b = session.addEvent(other, clip, 1000, 4000);

	// Fade In to Range Start: from the event's start to the range's start; a range that covers the start fades in
	// up to its end. Only the range's tracks.
	CHECK(run(client, "range.fades", {{"start", 2000}, {"end", 3000}, {"tracks", {track}}, {"fade", "in"}})
			  .at("events") == Json{a});
	CHECK(fadeLengths(client, a) == Lengths{1000, 0});
	CHECK(fadeLengths(client, b) == Lengths{0, 0});
	run(client, "range.fades", {{"start", 0}, {"end", 2500}, {"tracks", {track}}, {"fade", "in"}});
	CHECK(fadeLengths(client, a) == Lengths{1500, 0});

	// Fade Out from Range End: from the range's end to the event's end; one that covers the end from its start.
	run(client, "range.fades", {{"start", 3000}, {"end", 4000}, {"fade", "out"}});
	CHECK(fadeLengths(client, a) == Lengths{1500, 1000});
	CHECK(fadeLengths(client, b) == Lengths{0, 1000});
	run(client, "range.fades", {{"start", 4500}, {"end", 6000}, {"tracks", {other}}, {"fade", "out"}});
	CHECK(fadeLengths(client, b) == Lengths{0, 500});

	// Adjust Fades to Range: inside the event, both fades up to the range's edges.
	run(client, "range.fades", {{"start", 1200}, {"end", 4200}, {"tracks", {track}}, {"fade", "adjust"}});
	CHECK(fadeLengths(client, a) == Lengths{200, 800});
	// A fade that no longer fits shortens the other one.
	run(client, "range.fades", {{"start", 0}, {"end", 4500}, {"tracks", {track}}, {"fade", "adjust"}});
	CHECK(fadeLengths(client, a) == Lengths{3500, 500});

	// One undo step each.
	run(client, "history.undo");
	CHECK(fadeLengths(client, a) == Lengths{200, 800});

	CHECK_THAT(reject(client, "range.fades", {{"start", 6000}, {"end", 7000}, {"fade", "in"}}),
		ContainsSubstring("no audio event"));
	CHECK_THAT(
		reject(client, "range.fades", {{"start", 3000}, {"end", 3000}, {"fade", "in"}}), ContainsSubstring("empty"));
	CHECK(!client.call("range.fades", {{"start", 2000}, {"end", 3000}, {"fade", "sideways"}}).ok());
}

TEST_CASE("range.fades crossfades the events a range crosses, fits crossfades to it and removes them", "[unit]")
{
	const gnubase::test::TempDir dir;
	Session session;
	Client& client = session.client;
	const ObjectId track = session.addTrack();
	const ObjectId other = session.addTrack();
	const ObjectId clip = session.addClip(writeClip(dir, "one", 1, 20000, one));
	const ObjectId a = session.addEvent(track, clip, 0, 3000);    // 0 to 3000
	const ObjectId b = session.addEvent(track, clip, 2000, 3000); // 2000 to 5000
	const ObjectId c = session.addEvent(other, clip, 0, 3000);
	const ObjectId d = session.addEvent(other, clip, 2000, 3000);
	const auto crossfade = [&client](ObjectId id) { return eventOf(client, id).at("crossfade"); };

	// Crossfade (reference manual p. 388): where the range touches the overlap of events on its tracks, as
	// event.crossfade does it, fitted to the range; not in a range inside one event, away from its overlaps.
	CHECK_THAT(
		reject(client, "range.fades", {{"start", 3500}, {"end", 4500}, {"tracks", {track}}, {"fade", "crossfade"}}),
		ContainsSubstring("overlap"));
	CHECK(crossfadeFrom(client, b) == 0);
	CHECK(run(client, "range.fades", {{"start", 2200}, {"end", 2800}, {"tracks", {track}}, {"fade", "crossfade"}})
			  .at("events") == Json{b});
	CHECK(crossfadeFrom(client, b) == a);
	CHECK(crossfade(b).at("length") == 800);
	CHECK(crossfade(b).at("outLength") == 800);
	CHECK(crossfadeFrom(client, d) == 0);
	run(client, "event.crossfade", {{"events", {c, d}}});

	// Adjust Fades to Range on a crossfade (p. 389): its fade in to the range's end, its fade out from its start; the
	// events' own fades stay.
	run(client, "audioEvent.setFades", {{"event", b}, {"fadeIn", {{"length", 100}}}});
	CHECK(run(client, "range.fades", {{"start", 2200}, {"end", 2600}, {"tracks", {track}}, {"fade", "adjust"}})
			  .at("events") == Json{b});
	CHECK(crossfade(b).at("length") == 600);
	CHECK(crossfade(b).at("outLength") == 800);
	CHECK(fadeLengths(client, b) == Lengths{100, 0});
	CHECK(fadeLengths(client, a) == Lengths{0, 0});
	CHECK(crossfade(d).at("length") == 0);

	// Remove Fades on a range (p. 396): the crossfades that play in it.
	CHECK(run(client, "range.fades", {{"start", 2500}, {"end", 4000}, {"fade", "remove"}}).at("events") == Json{b, d});
	CHECK(crossfade(b).is_null());
	CHECK(crossfade(d).is_null());
	CHECK_THAT(reject(client, "range.fades", {{"start", 2500}, {"end", 4000}, {"fade", "remove"}}),
		ContainsSubstring("no crossfade"));
}

TEST_CASE("event.crossfade joins selected events with the overlapping ones next to them", "[unit]")
{
	const gnubase::test::TempDir dir;
	Session session;
	Client& client = session.client;
	const ObjectId track = session.addTrack();
	const ObjectId clip = session.addClip(writeClip(dir, "one", 1, 20000, one));
	const ObjectId a = session.addEvent(track, clip, 0, 3000);
	const ObjectId b = session.addEvent(track, clip, 2000, 3000);
	const ObjectId c = session.addEvent(track, clip, 4000, 3000, 17000); // up to its clip's end
	const ObjectId d = session.addEvent(track, clip, 8000, 1000);        // apart, from its clip's start

	// Two events: the crossfade between them, with the default settings.
	CHECK(run(client, "event.crossfade", {{"events", {a, b}}}).at("events") == Json{b});
	CHECK(crossfadeFrom(client, b) == a);
	CHECK(crossfadeFrom(client, c) == 0);
	CHECK(eventOf(client, b).at("crossfade").at("mode") == "equalGain");
	// One event: with the events on either side that it overlaps.
	run(client, "history.undo");
	CHECK(run(client, "event.crossfade", {{"events", {b}}}).at("events") == Json{b, c});
	CHECK(crossfadeFrom(client, b) == a);
	CHECK(crossfadeFrom(client, c) == b);

	CHECK_THAT(reject(client, "event.crossfade", {{"events", {d}}}), ContainsSubstring("overlap"));
	CHECK_THAT(reject(client, "event.crossfade", {{"events", {999}}}), ContainsSubstring("no audio event 999"));
}

TEST_CASE("event.crossfade lengthens events whose clips overlap", "[unit]")
{
	// Reference manual p. 388: where the events don't overlap but their clips do, the events are lengthened so that
	// they overlap by the default crossfade's length, and crossfade there.
	const gnubase::test::TempDir dir;
	Session session;
	Client& client = session.client;
	const ObjectId track = session.addTrack();
	const ObjectId clip = session.addClip(writeClip(dir, "one", 1, 20000, one));
	const ObjectId a = session.addEvent(track, clip, 0, 3000);
	const ObjectId b = session.addEvent(track, clip, 3000, 3000, 5000);
	const ObjectId c = session.addEvent(track, clip, 7000, 2000);
	const ObjectId d = session.addEvent(track, clip, 10000, 1000);        // nothing of its clip before it
	const ObjectId e = session.addEvent(track, clip, 12000, 1000, 19000); // nothing of its clip after it
	const ObjectId f = session.addEvent(track, clip, 13000, 1000);
	const auto span = [&client](ObjectId id)
	{
		const Json event = eventOf(client, id);
		return std::tuple{
			event.at("position").get<int64_t>(), event.at("offset").get<int64_t>(), event.at("length").get<int64_t>()};
	};

	// Events that meet: 10 ms (480 frames at 48 kHz) at first, centred where they meet.
	CHECK(run(client, "settings.get", {{"key", "editing.defaultCrossfade"}}).at("value").at("length") == 0.01);
	CHECK(run(client, "event.crossfade", {{"events", {a, b}}}).at("events") == Json{b});
	CHECK(span(a) == std::tuple{0, 0, 3240});
	CHECK(span(b) == std::tuple{2760, 4760, 3240});
	CHECK(crossfadeFrom(client, b) == a);
	CHECK(eventOf(client, b).at("crossfade").at("length") == 0); // the whole overlap
	CHECK(run(client, "history.get").at("steps").back().at("action") == "Crossfade");

	// With a gap, as far as the clips reach: d can't start earlier, so c ends the default length after d's start.
	run(client, "settings.set",
		{{"key", "editing.defaultCrossfade"},
			{"value", {{"mode", "equalGain"}, {"shape", "linear"}, {"outShape", "linear"}, {"length", 0.02}}}});
	CHECK(run(client, "event.crossfade", {{"events", {c, d}}}).at("events") == Json{d});
	CHECK(span(c) == std::tuple{7000, 0, 3960});
	CHECK(span(d) == std::tuple{10000, 0, 1000});
	CHECK(crossfadeFrom(client, d) == c);

	// Clips that don't overlap can't crossfade.
	CHECK_THAT(reject(client, "event.crossfade", {{"events", {e, f}}}), ContainsSubstring("overlap"));
	CHECK(span(e) == std::tuple{12000, 19000, 1000});

	// On a range, the events are lengthened over the range, if it reaches across where they meet: not over one
	// inside a next to b.
	run(client, "history.undo");
	run(client, "history.undo");
	CHECK_THAT(
		reject(client, "range.fades", {{"start", 100}, {"end", 200}, {"tracks", {track}}, {"fade", "crossfade"}}),
		ContainsSubstring("overlap"));
	CHECK(span(a) == std::tuple{0, 0, 3000});
	CHECK(span(b) == std::tuple{3000, 5000, 3000});
	CHECK(run(client, "range.fades", {{"start", 2900}, {"end", 3300}, {"tracks", {track}}, {"fade", "crossfade"}})
			  .at("events") == Json{b});
	CHECK(span(a) == std::tuple{0, 0, 3300});
	CHECK(span(b) == std::tuple{2900, 4900, 3100});
	CHECK(eventOf(client, b).at("crossfade").at("length") == 400);
}

TEST_CASE("event.crossfade takes events with the same start in the order of their ids", "[unit]")
{
	const gnubase::test::TempDir dir;
	Session session;
	Client& client = session.client;
	const ObjectId track = session.addTrack();
	const ObjectId clip = session.addClip(writeClip(dir, "one", 1, 20000, one));
	const ObjectId a = session.addEvent(track, clip, 0, 3000);
	const ObjectId first = session.addEvent(track, clip, 2000, 4000);
	const ObjectId second = session.addEvent(track, clip, 2000, 3000);
	CHECK(run(client, "event.crossfade", {{"events", {second, first, a}}}).at("events") == Json{first});
	CHECK(crossfadeFrom(client, first) == a);
	CHECK(crossfadeFrom(client, second) == 0);
}

TEST_CASE("event.removeFades removes the fades and crossfades at an event's ends", "[unit]")
{
	const gnubase::test::TempDir dir;
	Session session;
	Client& client = session.client;
	const ObjectId track = session.addTrack();
	const ObjectId clip = session.addClip(writeClip(dir, "one", 1, 20000, one));
	const ObjectId a = session.addEvent(track, clip, 0, 3000);
	const ObjectId b = session.addEvent(track, clip, 2000, 3000);
	run(client, "audioEvent.setFades", {{"event", a}, {"fadeIn", {{"length", 500}}}, {"fadeOut", {{"length", 400}}}});
	run(client, "audioEvent.setFades", {{"event", b}, {"fadeOut", {{"length", 300}}}});
	run(client, "crossfade.set", {{"from", a}, {"to", b}});

	// The fade in only: b's crossfade from a goes, its fade out stays.
	run(client, "event.removeFades", {{"events", {b}}, {"fadeOut", false}});
	CHECK(crossfadeFrom(client, b) == 0);
	CHECK(fadeLengths(client, b) == Lengths{0, 300});
	run(client, "history.undo");
	// The fade out of a: its crossfade into b goes too.
	run(client, "event.removeFades", {{"events", {a}}, {"fadeIn", false}});
	CHECK(fadeLengths(client, a) == Lengths{500, 0});
	CHECK(crossfadeFrom(client, b) == 0);
	// Both.
	CHECK(run(client, "event.removeFades", {{"events", {a, b}}}).at("events") == Json{a, b});
	CHECK(fadeLengths(client, a) == Lengths{0, 0});
	CHECK(fadeLengths(client, b) == Lengths{0, 0});
	CHECK_THAT(reject(client, "event.removeFades", {{"events", {999}}}), ContainsSubstring("no audio event 999"));
}

TEST_CASE("crossfade.nudge moves a crossfade's area, or the audio of the event fading in", "[unit]")
{
	// Reference manual pp. 390-394: Nudge in the crossfade editor, Move Fade and Move Audio, with the chaining mode.
	const gnubase::test::TempDir dir;
	Session session;
	Client& client = session.client;
	const ObjectId track = session.addTrack();
	const ObjectId clip = session.addClip(writeClip(dir, "one", 1, 20000, one));
	const ObjectId a = session.addEvent(track, clip, 0, 3000);
	const ObjectId b = session.addEvent(track, clip, 2000, 3000, 5000);
	const ObjectId c = session.addEvent(track, clip, 5000, 1000, 10000); // right after b
	const ObjectId d = session.addEvent(track, clip, 7000, 1000, 12000); // after a gap
	run(client, "crossfade.set", {{"from", a}, {"to", b}, {"length", 600}});
	using Span = std::tuple<int64_t, int64_t, int64_t>;
	const auto span = [&client](ObjectId id)
	{
		const Json event = eventOf(client, id);
		return Span{
			event.at("position").get<int64_t>(), event.at("offset").get<int64_t>(), event.at("length").get<int64_t>()};
	};
	const auto nudge = [&client, b](Json parameters)
	{
		parameters["event"] = b;
		return run(client, "crossfade.nudge", parameters);
	};
	const auto unchanged = [&]
	{
		CHECK(span(a) == Span{0, 0, 3000});
		CHECK(span(b) == Span{2000, 5000, 3000});
		CHECK(span(c) == Span{5000, 10000, 1000});
		CHECK(span(d) == Span{7000, 12000, 1000});
	};

	// Move Fade: the area moves, the audio stays where it is.
	CHECK(nudge({{"delta", 100}}).at("events") == Json{a, b});
	CHECK(span(a) == Span{0, 0, 3100});
	CHECK(span(b) == Span{2100, 5100, 2900});
	CHECK(crossfadeFrom(client, b) == a);
	CHECK(run(client, "history.get").at("steps").back().at("action") == "Nudge Crossfade");
	run(client, "history.undo");
	unchanged();

	// Without Symmetric Fades, the fade out's or the fade in's end of the area alone; a fade longer than the overlap
	// gets shorter.
	nudge({{"delta", -200}, {"move", "fadeOut"}});
	CHECK(span(a) == Span{0, 0, 2800});
	CHECK(span(b) == Span{2000, 5000, 3000});
	nudge({{"delta", 300}, {"move", "fadeIn"}});
	CHECK(span(b) == Span{2300, 5300, 2700});
	CHECK(eventOf(client, b).at("crossfade").at("length") == 500);
	run(client, "history.undo");
	run(client, "history.undo");
	unchanged();

	// Move Audio: the event fading in moves with its audio, the fade out's end with it, so the area keeps its size.
	// Until Gap moves the events after it up to the next gap, Until End all of them, None none.
	CHECK(nudge({{"delta", 100}, {"move", "audio"}, {"chaining", "untilGap"}}).at("events") == Json{a, b, c});
	CHECK(span(a) == Span{0, 0, 3100});
	CHECK(span(b) == Span{2100, 5000, 3000});
	CHECK(span(c) == Span{5100, 10000, 1000});
	CHECK(span(d) == Span{7000, 12000, 1000});
	run(client, "history.undo");
	nudge({{"delta", -100}, {"move", "audio"}, {"chaining", "untilEnd"}});
	CHECK(span(a) == Span{0, 0, 2900});
	CHECK(span(b) == Span{1900, 5000, 3000});
	CHECK(span(c) == Span{4900, 10000, 1000});
	CHECK(span(d) == Span{6900, 12000, 1000});
	run(client, "history.undo");
	nudge({{"delta", 100}, {"move", "audio"}});
	CHECK(span(b) == Span{2100, 5000, 3000});
	CHECK(span(c) == Span{5000, 10000, 1000});
	run(client, "history.undo");
	unchanged();

	// The chaining takes the track's audio parts on the lane after the events too (reference manual p. 391); a locked
	// one refuses the nudge, as a locked event does.
	const ObjectId part = run(client, "audioPart.add", {{"track", track}, {"position", 6000}, {"length", 500}})
							  .at("part")
							  .at("id")
							  .get<ObjectId>();
	const auto partPosition = [&client, part]
	{ return run(client, "event.get", {{"events", {part}}}).at("events").at(0).at("start").get<int64_t>(); };
	CHECK(nudge({{"delta", 100}, {"move", "audio"}, {"chaining", "untilGap"}}).at("events") == Json{a, b, c, part});
	CHECK(partPosition() == 6100);
	CHECK(span(d) == Span{7000, 12000, 1000});
	run(client, "history.undo");
	CHECK(nudge({{"delta", 100}, {"move", "audio"}, {"chaining", "untilEnd"}}).at("events") == Json{a, b, c, part, d});
	CHECK(partPosition() == 6100);
	run(client, "history.undo");
	nudge({{"delta", 100}, {"move", "audio"}});
	CHECK(partPosition() == 6000);
	run(client, "history.undo");
	run(client, "event.set", {{"events", {part}}, {"lock", true}});
	CHECK_THAT(
		reject(client, "crossfade.nudge", {{"event", b}, {"delta", 100}, {"move", "audio"}, {"chaining", "untilGap"}}),
		ContainsSubstring("locked"));
	CHECK(partPosition() == 6000);
	unchanged();

	// A nudge that would end the crossfade, or that the events can't follow, changes nothing.
	CHECK_THAT(reject(client, "crossfade.nudge", {{"event", b}, {"delta", 1000}, {"move", "fadeIn"}}),
		ContainsSubstring("end the crossfade"));
	CHECK_THAT(reject(client, "crossfade.nudge", {{"event", b}, {"delta", -2500}}), ContainsSubstring("can't move"));
	CHECK_THAT(reject(client, "crossfade.nudge", {{"event", c}, {"delta", 100}}), ContainsSubstring("no crossfade"));
	CHECK_THAT(reject(client, "crossfade.nudge", {{"event", b}, {"delta", 100}, {"chaining", "untilEnd"}}),
		ContainsSubstring("chaining"));
	unchanged();
}

TEST_CASE("fade and crossfade presets are the user's, kept in the settings folder", "[integration]")
{
	// Reference manual pp. 386 and 391: the fade dialog's and the crossfade editor's Presets pop-up menus.
	const gnubase::test::TempDir dir;
	// Curves drawn with points too.
	const Json points = {{{"position", 0.5}, {"gain", 0.25}}};
	const Json fades = {{"fadeIn", {{"shape", "sCurve"}, {"length", 0.1}}},
		{"fadeOut", {{"shape", "linear"}, {"length", 0.25}, {"points", points}, {"interpolation", "linear"}}}};
	const Json crossfade = {{"mode", "custom"}, {"shape", "linear"}, {"outShape", "sCurve"}, {"length", 0.05},
		{"points", points}, {"interpolation", "dampedSpline"}, {"outPoints", points}};
	{
		Engine engine(gnubase::audio::makeBackends(), dir.path());
		Client client{engine};
		const Json listed = run(client, "fade.presets");
		CHECK(listed.at("presets").empty());
		CHECK(listed.at("file").is_string());
		// The data of the last event of that name that arrived, null if none did.
		const auto lastEvent = [&client](const std::string& name)
		{
			Json data;
			while (const std::optional<gnubase::engine::Message> message = client.poll())
				if (const auto* event = std::get_if<gnubase::engine::Event>(&*message);
					event != nullptr && event->name == name)
					data = event->data;
			return data;
		};
		const Json other = {
			{"fadeIn", {{"shape", "linear"}, {"length", 0.5}}}, {"fadeOut", {{"shape", "linear"}, {"length", 0.5}}}};
		run(client, "fade.savePreset", {{"name", "Soft"}, {"fades", other}});
		CHECK(lastEvent("fade.presetsChanged") == Json{{"presets", Json::array({"Soft"})}});
		// Saving a name that is there replaces that preset.
		CHECK(run(client, "fade.savePreset", {{"name", "Soft"}, {"fades", fades}}).at("preset") ==
			Json{{"name", "Soft"}, {"factory", false}, {"fades", fades}});
		CHECK(run(client, "fade.presets").at("presets") ==
			Json::array({{{"name", "Soft"}, {"factory", false}, {"fades", fades}}}));
		run(client, "fade.savePreset", {{"name", "Gone"}, {"fades", fades}});
		CHECK(lastEvent("fade.presetsChanged") == Json{{"presets", Json::array({"Soft", "Gone"})}});
		run(client, "fade.removePreset", {{"name", "Gone"}});
		CHECK(lastEvent("fade.presetsChanged") == Json{{"presets", Json::array({"Soft"})}});
		CHECK_THAT(reject(client, "fade.removePreset", {{"name", "Gone"}}), ContainsSubstring("no fade preset Gone"));
		CHECK_THAT(reject(client, "fade.savePreset", {{"name", ""}, {"fades", fades}}), ContainsSubstring("name"));
		CHECK_THAT(reject(client, "fade.savePreset", {{"name", "Half"}, {"fades", {{"fadeIn", fades.at("fadeIn")}}}}),
			ContainsSubstring("fadeOut"));
		// Crossfade presets are a library of their own: the same name is another preset.
		run(client, "crossfade.savePreset", {{"name", "Soft"}, {"crossfade", crossfade}});
		CHECK(lastEvent("crossfade.presetsChanged") == Json{{"presets", Json::array({"Soft"})}});
		CHECK_THAT(
			reject(client, "crossfade.savePreset",
				{{"name", "Odd"},
					{"crossfade", {{"mode", "loud"}, {"shape", "linear"}, {"outShape", "linear"}, {"length", 0.01}}}}),
			ContainsSubstring("mode"));
		CHECK(run(client, "fade.presets").at("presets").size() == 1);
	}

	// They come back when GNUbase starts again.
	Engine engine(gnubase::audio::makeBackends(), dir.path());
	Client client{engine};
	CHECK(run(client, "fade.presets").at("presets") ==
		Json::array({{{"name", "Soft"}, {"factory", false}, {"fades", fades}}}));
	CHECK(run(client, "crossfade.presets").at("presets") ==
		Json::array({{{"name", "Soft"}, {"factory", false}, {"crossfade", crossfade}}}));
}
