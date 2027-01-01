// SPDX-License-Identifier: GPL-3.0-or-later
// Trim mode (#122, reference manual p. 888): a write pass in trim mode raises or lowers the volume curve of a
// previous pass by the change, keeping its shape.
#include "engine/document/automationtrim.h"
#include "engine/document/rendersnapshot.h"
#include "engine/engine.h"
#include "testutils/testutils.h"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

using namespace gnubase::engine;
using Catch::Approx;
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

	// Waits until the transport has played past a position; false after test::g_waitTimeout.
	bool waitPast(Client& client, int64_t past)
	{
		const auto deadline = std::chrono::steady_clock::now() + gnubase::test::g_waitTimeout;
		while (run(client, "transport.get").at("position").get<int64_t>() <= past)
		{
			if (std::chrono::steady_clock::now() > deadline)
				return false;
			std::this_thread::sleep_for(std::chrono::milliseconds(2));
		}
		return true;
	}

	struct Written
	{
		ObjectId id = 0;
		int64_t position = 0;
		double value = 0.0;
		std::string shape;
		double curve = 0.0;
		bool terminator = false;
	};

	// A write pass in trim mode: the dummy device running, an audio track with a write-enabled volume lane whose
	// points the test gives, playing. The trim freezes into the curve at the end of each pass unless the test says
	// otherwise (freezeTrim).
	struct TrimPass
	{
		Engine engine;
		Client client{engine};
		ObjectId track = 0;
		ObjectId channel = 0;
		ObjectId lane = 0;

		explicit TrimPass(const Json& points, const std::string& freezeTrim = "onPassEnd")
		{
			run(client, "audio.setDevice", {{"blockSize", 64}});
			const Json added = run(client, "track.add", {{"type", "audio"}, {"timeBase", "linear"}}).at("track");
			track = added.at("id").get<ObjectId>();
			channel = added.at("channel").get<ObjectId>();
			lane =
				run(client, "automationLane.add", {{"track", track}, {"target", {{"type", "volume"}}}, {"write", true}})
					.at("lane")
					.at("id")
					.get<ObjectId>();
			if (!points.empty())
				run(client, "automationPoint.add", {{"lane", lane}, {"points", points}});
			run(client, "automation.set", {{"trim", true}, {"freezeTrim", freezeTrim}});
			run(client, "audio.start");
			run(client, "transport.play");
		}
		~TrimPass() { run(client, "transport.stop"); }

		void write(double decibels) { run(client, "channel.set", {{"channel", channel}, {"volume", decibels}}); }

		std::vector<Written> points() { return pointsOf(lane); }

		// The lane's trim curve, kept apart from its points until it is frozen.
		std::vector<Written> trim() { return pointsOf(lane, "trim"); }

		std::vector<Written> pointsOf(ObjectId which, const std::string& key = "points")
		{
			std::vector<Written> list;
			const Json listed = run(client, "automationLane.list", {{"track", track}});
			for (const Json& each : listed.at("lanes"))
				if (each.at("id").get<ObjectId>() == which)
					for (const Json& point : each.at(key))
						list.push_back({point.at("id").get<ObjectId>(), point.at("position").get<int64_t>(),
							point.at("value").get<double>(), point.at("shape").get<std::string>(),
							point.value("curve", 0.0), point.value("terminator", false)});
			return list;
		}

		bool writing()
		{
			const Json lanes = run(client, "automation.get").at("writingLanes");
			return std::any_of(
				lanes.begin(), lanes.end(), [this](const Json& id) { return id.get<ObjectId>() == lane; });
		}
	};

	// A step at -6 dB from the start, -18 dB from 20 s on.
	Json stepCurve()
	{
		return Json::array({{{"position", 0}, {"value", -6.0}, {"shape", "step"}},
			{{"position", 960000}, {"value", -18.0}, {"shape", "step"}}});
	}

	// The value from a position on: the last point there.
	std::optional<double> valueAt(const std::vector<Written>& points, int64_t position)
	{
		std::optional<double> value;
		for (const Written& point : points)
			if (point.position == position)
				value = point.value;
		return value;
	}
}

TEST_CASE("trim mode shifts the previous curve by the change while the pass runs", "[integration]")
{
	SECTION("latch: the curve keeps its shape, raised by the change, up to the punch out")
	{
		// A ramp from -6 dB down to -30 dB over 100 s: wherever the pass writes, it trims the ramp.
		TrimPass pass(Json::array({{{"position", 0}, {"value", -6.0}}, {{"position", 4800000}, {"value", -30.0}}}));
		const auto original = [](int64_t position)
		{ return -6.0 - (24.0 * static_cast<double>(position) / 4800000.0); };
		REQUIRE(waitPast(pass.client, 4800));
		pass.write(-3.0);
		CHECK(pass.writing());
		REQUIRE(waitPast(pass.client, 14400));
		run(pass.client, "automation.punchOut", {{"lane", pass.lane}});
		const std::vector<Written> points = pass.points();
		REQUIRE(points.size() == 6);
		CHECK(points[0].position == 0);
		CHECK(points[0].value == -6.0);
		// The write: the ramp jumps to the value written, which trims it by that much.
		const int64_t written = points[1].position;
		CHECK(points[2].position == written);
		CHECK(points[1].value == Approx(original(written)));
		CHECK(points[2].value == -3.0);
		CHECK(points[2].shape == "linear");
		const double trim = -3.0 - original(written);
		// The punch out: the trimmed ramp up to there, then the ramp itself again.
		const int64_t punchOut = points[3].position;
		CHECK(punchOut > written);
		CHECK(points[4].position == punchOut);
		CHECK(points[3].value == Approx(original(punchOut) + trim));
		CHECK(points[4].value == Approx(original(punchOut)));
		CHECK(points[4].shape == "linear");
		CHECK(points[5].position == 4800000);
		CHECK(points[5].value == -30.0);
		CHECK(!pass.writing());
	}

	SECTION("touch: the curve returns to the previous one at the punch out")
	{
		TrimPass pass(stepCurve());
		run(pass.client, "automation.set", {{"writeMode", "touch"}});
		REQUIRE(waitPast(pass.client, 4800));
		pass.write(-3.0); // 3 dB above the step
		REQUIRE(waitPast(pass.client, 14400));
		run(pass.client, "automation.punchOut", {{"lane", pass.lane}});
		const std::vector<Written> points = pass.points();
		REQUIRE(points.size() == 4);
		CHECK(points[0].value == -6.0);
		CHECK(points[1].value == -3.0);
		CHECK(points[1].shape == "linear"); // ramps back
		CHECK(points[2].position > points[1].position);
		CHECK(points[2].value == -6.0); // the previous curve
		CHECK(points[2].shape == "step");
		CHECK(points[3].position == 960000);
		CHECK(points[3].value == -18.0);
	}

	SECTION("crossover: the pass ends when the change crosses the previous curve")
	{
		TrimPass pass(stepCurve());
		run(pass.client, "automation.set", {{"writeMode", "crossover"}});
		REQUIRE(waitPast(pass.client, 4800));
		pass.write(-3.0);
		REQUIRE(waitPast(pass.client, 9600));
		CHECK(pass.writing());
		pass.write(-9.0); // below the step at -6: crossed
		CHECK(!pass.writing());
		const std::vector<Written> points = pass.points();
		REQUIRE(!points.empty());
		CHECK(points.back().position == 960000);
		CHECK(points.back().value == -18.0);
	}

	SECTION("fill to start trims the curve from the start of the project to the punch out")
	{
		TrimPass pass(stepCurve());
		run(pass.client, "automation.set", {{"fillToStart", true}});
		REQUIRE(waitPast(pass.client, 4800));
		pass.write(-3.0);
		REQUIRE(waitPast(pass.client, 9600));
		run(pass.client, "automation.punchOut", {{"lane", pass.lane}});
		const std::vector<Written> points = pass.points();
		CHECK(valueAt(points, 0) == -3.0);
		CHECK(valueAt(points, 960000) == -18.0);
	}

	SECTION("the curve outside the pass keeps its points as they are")
	{
		// A bent segment before the punch in, a linear last point after the punch out.
		TrimPass pass(Json::array({{{"position", 0}, {"value", -6.0}, {"shape", "curve"}, {"curve", 0.5}},
			{{"position", 2400}, {"value", -12.0}, {"shape", "linear"}},
			{{"position", 960000}, {"value", -18.0}, {"shape", "linear"}}}));
		REQUIRE(waitPast(pass.client, 4800));
		pass.write(-3.0);
		REQUIRE(waitPast(pass.client, 14400));
		run(pass.client, "automation.punchOut", {{"lane", pass.lane}});
		const std::vector<Written> points = pass.points();
		REQUIRE(points.size() >= 3);
		CHECK(points[0].position == 0);
		CHECK(points[0].value == -6.0);
		CHECK(points[0].shape == "curve");
		CHECK(points[0].curve == 0.5);
		CHECK(points[1].position == 2400);
		CHECK(points[1].shape == "linear");
		CHECK(points.back().position == 960000);
		CHECK(points.back().value == -18.0);
		CHECK(points.back().shape == "linear");
	}

	SECTION("fill loop with the right locator inside the pass: the trim goes on from there")
	{
		TrimPass pass(stepCurve());
		run(pass.client, "transport.set", {{"left", 0}, {"right", 9600}});
		run(pass.client, "automation.set", {{"fillLoop", true}});
		REQUIRE(waitPast(pass.client, 4800));
		pass.write(-3.0); // 3 dB above the step
		REQUIRE(waitPast(pass.client, 14400));
		run(pass.client, "automation.punchOut", {{"lane", pass.lane}});
		const std::vector<Written> points = pass.points();
		// Raised by 3 dB from the left locator up to the punch out, where the step itself comes back: the point
		// at 0 holds the trimmed value as a step, so the curve is -3 dB from there up to the punch out, and no
		// point is added where the trim holds that one value and the lane has none.
		const auto trimmed = std::find_if(points.begin(), points.end(),
			[](const Written& point) { return point.position == 0 && point.value == -3.0; });
		REQUIRE(trimmed != points.end());
		CHECK(trimmed->shape == "step");
		REQUIRE(points.size() >= 2);
		const int64_t punchOut = points[points.size() - 2].position;
		CHECK(punchOut > 9600);
		CHECK(valueAt(points, punchOut) == -6.0);
		for (const Written& point : points)
			if (point.position > 0 && point.position < punchOut)
				CHECK(point.value == -3.0);
	}

	SECTION("fill loop with the locators before the punch in keeps the curve between them as it is")
	{
		// A bent segment between the right locator and the punch in.
		TrimPass pass(Json::array({{{"position", 0}, {"value", -6.0}, {"shape", "linear"}},
			{{"position", 3000}, {"value", -12.0}, {"shape", "curve"}, {"curve", 0.5}},
			{{"position", 4200}, {"value", -16.0}, {"shape", "linear"}},
			{{"position", 960000}, {"value", -18.0}, {"shape", "linear"}}}));
		const std::vector<Written> before = pass.points();
		REQUIRE(before.size() == 4);
		run(pass.client, "transport.set", {{"left", 0}, {"right", 2400}});
		run(pass.client, "automation.set", {{"fillLoop", true}});
		REQUIRE(waitPast(pass.client, 4800));
		pass.write(-3.0);
		REQUIRE(waitPast(pass.client, 14400));
		run(pass.client, "automation.punchOut", {{"lane", pass.lane}});
		const std::vector<Written> points = pass.points();
		// Between the right locator and the punch in the trim is 0: the curve there keeps its points as they
		// are, with their ids, shapes and bends.
		std::vector<Written> between;
		for (const Written& point : points)
			if (point.position > 2400 && point.position < 4800)
				between.push_back(point);
		REQUIRE(between.size() == 2);
		CHECK(between[0].id == before[1].id);
		CHECK(between[0].position == 3000);
		CHECK(between[0].value == -12.0);
		CHECK(between[0].shape == "curve");
		CHECK(between[0].curve == 0.5);
		CHECK(between[1].id == before[2].id);
		CHECK(between[1].position == 4200);
		CHECK(between[1].value == -16.0);
		CHECK(between[1].shape == "linear");
		// The point after the punch out keeps its id too.
		const auto last =
			std::find_if(points.begin(), points.end(), [&](const Written& point) { return point.id == before[3].id; });
		REQUIRE(last != points.end());
		CHECK(last->position == 960000);
		CHECK(last->value == -18.0);
	}

	SECTION("fill loop with the locators after the punch out keeps the curve between the pass and them as it is")
	{
		// A bent segment between the punch out and the left locator, seconds after the punch out, so that a
		// loaded machine that punches out late still does it before the segment.
		TrimPass pass(Json::array({{{"position", 0}, {"value", -6.0}, {"shape", "linear"}},
			{{"position", 480000}, {"value", -12.0}, {"shape", "curve"}, {"curve", 0.5}},
			{{"position", 482000}, {"value", -14.0}, {"shape", "linear"}},
			{{"position", 960000}, {"value", -18.0}, {"shape", "linear"}}}));
		const std::vector<Written> before = pass.points();
		REQUIRE(before.size() == 4);
		run(pass.client, "transport.set", {{"left", 500000}, {"right", 600000}});
		run(pass.client, "automation.set", {{"fillLoop", true}});
		REQUIRE(waitPast(pass.client, 4800));
		pass.write(-3.0);
		REQUIRE(waitPast(pass.client, 14400));
		run(pass.client, "automation.punchOut", {{"lane", pass.lane}});
		const std::vector<Written> points = pass.points();
		// Between the punch out and the left locator the trim is 0: the bent segment there keeps its point.
		const auto bent =
			std::find_if(points.begin(), points.end(), [&](const Written& point) { return point.id == before[1].id; });
		REQUIRE(bent != points.end());
		CHECK(bent->position == 480000);
		CHECK(bent->value == -12.0);
		CHECK(bent->shape == "curve");
		CHECK(bent->curve == 0.5);
		const auto next =
			std::find_if(points.begin(), points.end(), [&](const Written& point) { return point.id == before[2].id; });
		REQUIRE(next != points.end());
		CHECK(next->position == 482000);
		CHECK(next->value == -14.0);
		CHECK(next->shape == "linear");
	}

	SECTION("fill gaps has no effect in trim mode")
	{
		TrimPass pass(Json::array({{{"position", 0}, {"value", -6.0}, {"shape", "step"}},
			{{"position", 480000}, {"value", -6.0}, {"shape", "step"}, {"terminator", true}},
			{{"position", 720000}, {"value", -12.0}, {"shape", "step"}}}));
		run(pass.client, "automation.set", {{"fillGaps", true}});
		REQUIRE(waitPast(pass.client, 4800));
		pass.write(-3.0);
		REQUIRE(waitPast(pass.client, 14400));
		run(pass.client, "automation.punchOut", {{"lane", pass.lane}});
		const std::vector<Written> points = pass.points();
		REQUIRE(points.size() >= 2);
		const Written& gap = points[points.size() - 2];
		CHECK(gap.position == 480000);
		CHECK(gap.value == -6.0);
		CHECK(gap.terminator); // still a gap, not filled with the change
		CHECK(points.back().position == 720000);
		CHECK(points.back().value == -12.0);
	}

	SECTION("a pan lane writes as usual: trim acts on volume lanes only")
	{
		TrimPass pass(stepCurve());
		const ObjectId pan = run(
			pass.client, "automationLane.add", {{"track", pass.track}, {"target", {{"type", "pan"}}}, {"write", true}})
								 .at("lane")
								 .at("id")
								 .get<ObjectId>();
		REQUIRE(waitPast(pass.client, 4800));
		// Without points a lane in trim mode has nothing to trim; the pan lane writes the value.
		run(pass.client, "channel.set", {{"channel", pass.channel}, {"pan", 0.5}});
		REQUIRE(waitPast(pass.client, 9600));
		run(pass.client, "automation.punchOut", {{"lane", pan}});
		const std::vector<Written> points = pass.pointsOf(pan);
		REQUIRE(points.size() >= 2);
		CHECK(points[0].value == 0.0); // before the write, from the project's start (#2990)
		CHECK(points[1].position > 0);
		CHECK(points[1].value == 0.5);
		CHECK(pass.points().size() == 2); // the volume curve untouched
	}

	SECTION("a lane without a curve has nothing to trim")
	{
		TrimPass pass(Json::array());
		REQUIRE(waitPast(pass.client, 4800));
		pass.write(-3.0);
		CHECK(!pass.writing());
		CHECK(pass.points().empty());
	}
}

TEST_CASE("trimmedCurve adds a trim curve to an automation curve", "[unit]")
{
	const auto curve = [](std::initializer_list<AutomationPoint> points)
	{
		std::map<ObjectId, AutomationPoint> map;
		ObjectId id = 1;
		for (AutomationPoint point : points)
		{
			point.id = id++;
			map[point.id] = point;
		}
		return map;
	};
	const auto point = [](int64_t position, double value, AutomationShape shape, bool terminator = false)
	{
		AutomationPoint made;
		made.position = {gnubase::time::TimeBase::Linear, position};
		made.value = value;
		made.shape = shape;
		made.terminator = terminator;
		return made;
	};

	SECTION("a ramp keeps its shape, and the trim's jumps are jumps")
	{
		const auto points = curve({point(0, -6.0, AutomationShape::Linear), point(1000, -16.0, AutomationShape::Step)});
		const auto trim = curve({point(500, 2.0, AutomationShape::Step)});
		const std::vector<AutomationPoint> result = trimmedCurve(points, trim, false, -144.0, 6.0);
		REQUIRE(result.size() == 4);
		CHECK(result[0].value == -6.0); // no trim before its first point
		CHECK(result[1].position.value == 500);
		CHECK(result[1].value == Approx(-11.0));
		CHECK(result[2].position.value == 500);
		CHECK(result[2].value == Approx(-9.0));
		CHECK(result[2].shape == AutomationShape::Linear);
		CHECK(result[3].position.value == 1000);
		CHECK(result[3].value == Approx(-14.0)); // the trim's last value holds
	}

	SECTION("gaps stay gaps, and a bent segment the varying trim cuts becomes eight straight pieces")
	{
		AutomationPoint bent = point(0, -6.0, AutomationShape::Curve);
		bent.curve = 0.5;
		const auto points = curve(
			{bent, point(800, -12.0, AutomationShape::Linear, true), point(2000, -20.0, AutomationShape::Linear)});
		const auto trim = curve({point(0, 1.0, AutomationShape::Linear), point(1500, 5.0, AutomationShape::Linear)});
		const std::vector<AutomationPoint> result = trimmedCurve(points, trim, false, -144.0, 6.0);
		// The trim starts at 0: there the curve arrives from before at its own value, then jumps.
		REQUIRE(result.size() == 11); // 0 twice, seven pieces, the terminator at 800, 2000; nothing at 1500 in the gap
		CHECK(result[0].value == -6.0);
		CHECK(result[1].position.value == 0);
		CHECK(result[1].value == -5.0);
		CHECK(result[2].position.value == 100);
		CHECK(result[2].shape == AutomationShape::Linear);
		CHECK(result[9].position.value == 800);
		CHECK(result[9].value == Approx(-12.0 + 1.0 + (4.0 * 800.0 / 1500.0))); // the trim there: 1 + 4 * 800/1500
		CHECK(result[9].terminator);
		CHECK(result[10].position.value == 2000);
		CHECK(result[10].value == -15.0);
	}

	SECTION("where the trim holds one value between its points, the curve keeps its points and bends")
	{
		AutomationPoint bent = point(1000, -8.0, AutomationShape::Curve);
		bent.curve = 0.5;
		const auto points =
			curve({point(0, -6.0, AutomationShape::Linear), bent, point(5000, -20.0, AutomationShape::Linear)});
		// Trimmed by 2 from 500 to 2500, by 0 from 2500 to 3500, then varying from 3500 on.
		const auto trim = curve({point(500, 2.0, AutomationShape::Step), point(2500, 2.0, AutomationShape::Step),
			point(2500, 0.0, AutomationShape::Step), point(3500, 4.0, AutomationShape::Linear)});
		const std::vector<AutomationPoint> result = trimmedCurve(points, trim, false, -144.0, 6.0);
		REQUIRE(result.size() == 9);
		CHECK(result[0].id == 1); // before the trim's first point: as it is
		CHECK(result[0].value == -6.0);
		// Inside the stretch from 500 to 2500 the bent segment's point keeps its id, shape and value, shifted
		// by 2, its bend scaled to the part of the segment up to 2500.
		CHECK(result[3].position.value == 1000);
		CHECK(result[3].id == 2);
		CHECK(result[3].value == Approx(-6.0));
		CHECK(result[3].shape == AutomationShape::Curve);
		CHECK(result[3].curve == Approx(0.5 * 1500.0 / 4000.0));
		// The segment from 2500 goes to the stretch's end at 3500, so its bend covers only that part of the
		// original segment, and again at the trim's last point.
		CHECK(result[5].position.value == 2500);
		CHECK(result[5].shape == AutomationShape::Curve);
		CHECK(result[5].curve == Approx(0.5 * 1000.0 / 4000.0));
		CHECK(result[7].position.value == 3500);
		CHECK(result[7].shape == AutomationShape::Curve);
		CHECK(result[7].curve == Approx(0.5 * 1500.0 / 4000.0));
		CHECK(result[8].id == 3); // after the trim's last point: as it is, shifted by its last value
		CHECK(result[8].position.value == 5000);
		CHECK(result[8].value == Approx(-16.0));
		// The kept bends play the original's parts of the segment, shifted by the trim there.
		const auto played = [](double from, double to, double bend, double t)
		{
			const double k = 6.0 * bend;
			return from + ((to - from) * (1.0 - std::exp(-k * t)) / (1.0 - std::exp(-k)));
		};
		CHECK(result[5].value == Approx(played(-8.0, -20.0, 0.5, 1500.0 / 4000.0)));
		CHECK(played(result[3].value, result[4].value, result[3].curve, 0.5) ==
			Approx(played(-8.0, -20.0, 0.5, 1500.0 / 4000.0 * 0.5) + 2.0));
		CHECK(played(result[5].value, result[6].value, result[5].curve, 0.5) ==
			Approx(played(-8.0, -20.0, 0.5, (1500.0 / 4000.0) + (0.5 * 1000.0 / 4000.0))));
	}

	SECTION("a jump at one position inside a stretch keeps both lane points with their ids")
	{
		const auto points = curve({point(0, -6.0, AutomationShape::Linear), point(1000, -10.0, AutomationShape::Linear),
			point(1000, -14.0, AutomationShape::Step), point(5000, -20.0, AutomationShape::Linear)});
		// Trimmed by a constant 2 from 500 to 3000.
		const auto trim = curve({point(500, 2.0, AutomationShape::Step), point(3000, 2.0, AutomationShape::Step),
			point(3000, 0.0, AutomationShape::Step)});
		const std::vector<AutomationPoint> result = trimmedCurve(points, trim, false, -144.0, 6.0);
		REQUIRE(result.size() == 7);
		// Both points at 1000 keep their ids, shifted by 2.
		CHECK(result[3].position.value == 1000);
		CHECK(result[3].id == 2);
		CHECK(result[3].value == Approx(-8.0));
		CHECK(result[3].shape == AutomationShape::Linear);
		CHECK(result[4].position.value == 1000);
		CHECK(result[4].id == 3);
		CHECK(result[4].value == Approx(-12.0));
		CHECK(result[4].shape == AutomationShape::Step);
	}

	SECTION("a merged stretch over a bent segment adds no point where the lane has none")
	{
		AutomationPoint bent = point(1000, -8.0, AutomationShape::Curve);
		bent.curve = 0.5;
		const auto points =
			curve({point(0, -6.0, AutomationShape::Linear), bent, point(5000, -20.0, AutomationShape::Linear)});
		// Two trim segments holding the same value 2, merged into one stretch from 500 to 3000.
		const auto trim = curve({point(500, 2.0, AutomationShape::Step), point(1500, 2.0, AutomationShape::Step),
			point(3000, 0.0, AutomationShape::Step)});
		const std::vector<AutomationPoint> result = trimmedCurve(points, trim, false, -144.0, 6.0);
		REQUIRE(result.size() == 7);
		// The bent segment's point keeps its id, and its bend scaled to the part up to the stretch's end.
		CHECK(result[3].position.value == 1000);
		CHECK(result[3].id == 2);
		CHECK(result[3].shape == AutomationShape::Curve);
		CHECK(result[3].curve == Approx(0.5 * 2000.0 / 4000.0));
		// The trim's point at 1500, inside the merged stretch where the lane has no point, adds nothing.
		CHECK(std::none_of(
			result.begin(), result.end(), [](const AutomationPoint& point) { return point.position.value == 1500; }));
	}

	SECTION("outside the trim's points the curve keeps its points, and bent segments the trim cuts keep their bend")
	{
		AutomationPoint bent = point(0, 0.0, AutomationShape::Curve);
		bent.curve = 0.5;
		const auto points = curve({bent, point(1000, -10.0, AutomationShape::Linear)});
		// Trimmed by 2 from 200 to 600, the trim returning to 0 there.
		const auto trim = curve({point(200, 2.0, AutomationShape::Step), point(600, 2.0, AutomationShape::Step),
			point(600, 0.0, AutomationShape::Step)});
		const std::vector<AutomationPoint> result = trimmedCurve(points, trim, false, -144.0, 6.0);
		REQUIRE(result.size() >= 4);
		// Before the trim: the point itself, its bend scaled to the part up to 200, so it plays as before.
		CHECK(result.front().id == 1);
		CHECK(result.front().shape == AutomationShape::Curve);
		CHECK(result.front().curve == Approx(0.1));
		// After it: the point itself, still linear though it is the last.
		CHECK(result.back().id == 2);
		CHECK(result.back().value == -10.0);
		CHECK(result.back().shape == AutomationShape::Linear);
		// From 600 on, the rest of the bend.
		const AutomationPoint& resumed = result[result.size() - 2];
		CHECK(resumed.position.value == 600);
		CHECK(resumed.id == 0);
		CHECK(resumed.shape == AutomationShape::Curve);
		CHECK(resumed.curve == Approx(0.2));
		const auto played = [](double from, double to, double bend, double t)
		{
			const double k = 6.0 * bend;
			return from + ((to - from) * (1.0 - std::exp(-k * t)) / (1.0 - std::exp(-k)));
		};
		CHECK(resumed.value == Approx(played(0.0, -10.0, 0.5, 0.6)));
		CHECK(played(resumed.value, -10.0, resumed.curve, 0.5) == Approx(played(0.0, -10.0, 0.5, 0.8)));
		CHECK(played(0.0, result[1].value, result.front().curve, 0.5) == Approx(played(0.0, -10.0, 0.5, 0.1)));
	}

	SECTION("with virgin territory nothing is trimmed outside the curve, and values stay in range")
	{
		const auto points = curve({point(100, 4.0, AutomationShape::Step), point(200, 0.0, AutomationShape::Step)});
		const auto trim = curve({point(0, 3.0, AutomationShape::Step), point(300, -3.0, AutomationShape::Step)});
		const std::vector<AutomationPoint> result = trimmedCurve(points, trim, true, -144.0, 6.0);
		REQUIRE(result.size() == 2);
		CHECK(result[0].value == 6.0); // 7 dB, clamped
		CHECK(result[1].value == 3.0);
		CHECK(trimmedCurve({}, trim, false, -144.0, 6.0).empty());
	}
}

TEST_CASE("a trim curve stays apart from the curve until it is frozen", "[integration]")
{
	SECTION("manually: the pass writes the trim curve, and automation.freezeTrim merges it, with undo")
	{
		TrimPass pass(stepCurve(), "manually");
		REQUIRE(waitPast(pass.client, 4800));
		pass.write(-3.0); // 3 dB above the step
		REQUIRE(waitPast(pass.client, 14400));
		run(pass.client, "automation.punchOut", {{"lane", pass.lane}});
		// The curve stays as it was; the change is the trim curve: +3 dB from the write to the punch out.
		const std::vector<Written> points = pass.points();
		REQUIRE(points.size() == 2);
		CHECK(points[0].value == -6.0);
		CHECK(points[1].value == -18.0);
		const std::vector<Written> trim = pass.trim();
		REQUIRE(trim.size() == 3);
		const int64_t written = trim[0].position;
		CHECK(trim[0].value == 3.0);
		const int64_t punchOut = trim[1].position;
		CHECK(punchOut > written);
		CHECK(trim[1].value == 3.0);
		CHECK(trim[2].position == punchOut);
		CHECK(trim[2].value == 0.0);

		run(pass.client, "transport.stop");
		const Json frozen = run(pass.client, "automation.freezeTrim", {{"lane", pass.lane}});
		CHECK(frozen.at("lanes") == Json::array({pass.lane}));
		const std::vector<Written> merged = pass.points();
		CHECK(pass.trim().empty());
		CHECK(valueAt(merged, 0) == -6.0);
		CHECK(valueAt(merged, written) == -3.0);
		CHECK(valueAt(merged, punchOut) == -6.0);
		CHECK(valueAt(merged, 960000) == -18.0);

		// One undo step brings the trim curve back.
		run(pass.client, "history.undo");
		CHECK(pass.points().size() == 2);
		CHECK(pass.trim().size() == 3);
	}

	SECTION("on leaving trim mode: switching trim off freezes the trim curves")
	{
		TrimPass pass(stepCurve(), "onLeavingTrimMode");
		REQUIRE(waitPast(pass.client, 4800));
		pass.write(-3.0);
		REQUIRE(waitPast(pass.client, 14400));
		run(pass.client, "automation.punchOut", {{"lane", pass.lane}});
		const std::vector<Written> trim = pass.trim();
		REQUIRE(!trim.empty());
		run(pass.client, "automation.set", {{"trim", false}});
		CHECK(pass.trim().empty());
		CHECK(valueAt(pass.points(), trim[0].position) == -3.0);
	}

	SECTION("a pass over a trim curve replaces it from the punch in and brings the rest back after the punch out")
	{
		TrimPass pass(stepCurve(), "manually");
		run(pass.client, "automationLane.set",
			{{"lane", pass.lane},
				{"trim",
					Json::array({{{"position", 0}, {"value", 2.0}, {"shape", "step"}},
						{{"position", 960000}, {"value", 1.0}, {"shape", "step"}}})}});
		REQUIRE(waitPast(pass.client, 4800));
		pass.write(-3.0); // 3 dB above the step: the trim there
		REQUIRE(waitPast(pass.client, 14400));
		run(pass.client, "automation.punchOut", {{"lane", pass.lane}});
		const std::vector<Written> trim = pass.trim();
		REQUIRE(trim.size() == 5);
		CHECK(trim[0].position == 0);
		CHECK(trim[0].value == 2.0); // before the pass, as it was
		CHECK(trim[1].value == 3.0);
		const int64_t punchOut = trim[2].position;
		CHECK(trim[2].value == 3.0);
		CHECK(trim[3].position == punchOut);
		CHECK(trim[3].value == 2.0); // back to the trim curve the pass started with
		CHECK(trim[4].position == 960000);
		CHECK(trim[4].value == 1.0);
		CHECK(pass.points().size() == 2);
	}

	SECTION("crossover: the pass ends where it crosses the curve trimmed by the trim curve it started with")
	{
		TrimPass pass(stepCurve(), "manually");
		run(pass.client, "automation.set", {{"writeMode", "crossover"}});
		run(pass.client, "automationLane.set",
			{{"lane", pass.lane}, {"trim", Json::array({{{"position", 0}, {"value", 2.0}, {"shape", "step"}}})}});
		REQUIRE(waitPast(pass.client, 4800));
		pass.write(-1.0); // above the trimmed step at -4 dB
		REQUIRE(waitPast(pass.client, 9600));
		CHECK(pass.writing());
		pass.write(-5.0); // below -4 dB, though still above the step without its trim at -6 dB: crossed
		CHECK(!pass.writing());
	}
}

namespace
{
	// An audio track in samples with a volume lane on stepCurve(); its id and the lane's.
	std::pair<ObjectId, ObjectId> volumeLane(Client& client)
	{
		const ObjectId track =
			run(client, "track.add", {{"type", "audio"}, {"timeBase", "linear"}}).at("track").at("id").get<ObjectId>();
		const ObjectId lane = run(client, "automationLane.add", {{"track", track}, {"target", {{"type", "volume"}}}})
								  .at("lane")
								  .at("id")
								  .get<ObjectId>();
		run(client, "automationPoint.add", {{"lane", lane}, {"points", stepCurve()}, {"trim", false}});
		return {track, lane};
	}

	Json laneJson(Client& client, ObjectId lane)
	{
		const Json lanes = run(client, "automationLane.list").at("lanes");
		for (const Json& each : lanes)
			if (each.at("id") == lane)
				return each;
		FAIL("no lane " << lane);
	}

	// The value from a position on of a lane as automationLane.list gives it: its last point there.
	std::optional<double> valueAt(const Json& lane, int64_t position)
	{
		std::optional<double> value;
		for (const Json& point : lane.at("points"))
			if (point.at("position") == position)
				value = point.at("value").get<double>();
		return value;
	}

	// What a lane of step points plays at a position: its last point at or before it plus its trim curve's (dB).
	double playedAt(const Json& lane, int64_t position)
	{
		const auto stepAt = [position](const Json& points)
		{
			double value = 0.0;
			int64_t last = -1;
			for (const Json& point : points)
				if (point.at("position").get<int64_t>() <= position && point.at("position").get<int64_t>() >= last)
				{
					last = point.at("position").get<int64_t>();
					value = point.at("value").get<double>();
				}
			return value;
		};
		return stepAt(lane.at("points")) + (lane.at("trim").empty() ? 0.0 : stepAt(lane.at("trim")));
	}

	void setTrim(Client& client, ObjectId lane, int64_t position, double value)
	{
		run(client, "automationLane.set",
			{{"lane", lane}, {"trim", Json::array({{{"position", position}, {"value", value}, {"shape", "step"}}})}});
	}
}

TEST_CASE("automation.freezeTrim freezes the lanes of the tracks given, and freezing nothing changes nothing", "[unit]")
{
	Engine engine;
	Client client{engine};
	const auto [first, firstLane] = volumeLane(client);
	const auto [second, secondLane] = volumeLane(client);
	setTrim(client, firstLane, 48000, -4.5);
	setTrim(client, secondLane, 48000, 3.0);
	const auto revision = [&client]() { return run(client, "project.revision"); };

	// Freeze Trim Automation of Selected Tracks (reference manual p. 889): only the first track's lane.
	CHECK(run(client, "automation.freezeTrim", {{"tracks", {first}}}).at("lanes") == Json::array({firstLane}));
	const Json frozen = laneJson(client, firstLane);
	CHECK(frozen.at("trim").empty());
	CHECK(valueAt(frozen, 48000) == -10.5);
	CHECK(valueAt(frozen, 960000) == -22.5);
	CHECK(laneJson(client, secondLane).at("trim").size() == 1);
	CHECK(laneJson(client, secondLane).at("points").size() == 2);

	// Nothing to freeze: the project stays as it is.
	const Json before = revision();
	CHECK(run(client, "automation.freezeTrim", {{"lane", firstLane}}).at("lanes").empty());
	CHECK(run(client, "automation.freezeTrim", {{"tracks", {first}}}).at("lanes").empty());
	CHECK(revision() == before);

	// On Leaving Trim Mode (p. 894): switching trim off freezes the second lane, one undo step.
	run(client, "automation.set", {{"trim", true}, {"freezeTrim", "onLeavingTrimMode"}});
	run(client, "automation.set", {{"trim", false}});
	CHECK(laneJson(client, secondLane).at("trim").empty());
	CHECK(valueAt(laneJson(client, secondLane), 960000) == -15.0);
	run(client, "history.undo");
	CHECK(laneJson(client, secondLane).at("trim").size() == 1);
	CHECK(laneJson(client, secondLane).at("points").size() == 2);
	CHECK(run(client, "automation.get").at("freezeTrim") == "onLeavingTrimMode");
	run(client, "history.redo");
	CHECK(laneJson(client, secondLane).at("trim").empty());

	// With no trim curve left, switching trim on and off changes nothing.
	const Json unfrozen = revision();
	run(client, "automation.set", {{"trim", true}});
	run(client, "automation.set", {{"trim", false}});
	CHECK(revision() == unfrozen);
}

TEST_CASE("a trim curve moves with the points and stays in range when the project changes", "[unit]")
{
	Engine engine;
	Client client{engine};
	const auto [track, lane] = volumeLane(client);
	setTrim(client, lane, 960000, -4.5); // where the step's second point is
	const auto positions = [&client, lane = lane]()
	{
		const Json each = laneJson(client, lane);
		return std::make_pair(
			each.at("points")[1].at("position").get<int64_t>(), each.at("trim")[0].at("position").get<int64_t>());
	};

	// Another time base and a new sample rate keep the trim curve at the same time as the points.
	run(client, "track.set", {{"track", track}, {"timeBase", "musical"}});
	CHECK(positions().second == positions().first);
	CHECK(positions().first != 960000);
	run(client, "track.set", {{"track", track}, {"timeBase", "linear"}});
	CHECK(positions() == std::pair<int64_t, int64_t>{960000, 960000});
	run(client, "project.set", {{"sampleRate", 96000.0}});
	CHECK(positions() == std::pair<int64_t, int64_t>{1920000, 1920000});

	// A lower fader top limits the trim curve's changes to the smaller range, so the saved project opens.
	run(client, "project.set", {{"maxVolume", 12.0}});
	setTrim(client, lane, 0, 155.0);
	run(client, "project.set", {{"maxVolume", 6.0}});
	CHECK(laneJson(client, lane).at("trim")[0].at("value") == 150.0);
	const gnubase::test::TempDir dir;
	const std::string path = (dir.path() / "range.dawproject").u8string();
	run(client, "project.save", {{"path", path}});
	run(client, "project.load", {{"path", path}});
	CHECK(laneJson(client, lane).at("trim")[0].at("value") == 150.0);
}

TEST_CASE("an imported track takes its trim curve along, limited to the project's range", "[unit]")
{
	Engine engine;
	Client client{engine};
	const gnubase::test::TempDir dir;
	const std::string archive = (dir.path() / "loud.dawproject").u8string();
	run(client, "project.set", {{"maxVolume", 12.0}});
	const auto [track, lane] = volumeLane(client);
	setTrim(client, lane, 0, 155.0); // a change past the range of a project at +6 dB
	run(client, "track.export", {{"tracks", {track}}, {"path", archive}});

	run(client, "project.new");
	run(client, "project.set", {{"maxVolume", 6.0}});
	run(client, "track.import", {{"path", archive}});
	const auto importedTrim = [&client]()
	{
		const Json lanes = run(client, "automationLane.list").at("lanes");
		REQUIRE(lanes.size() == 1);
		return lanes[0].at("trim");
	};
	REQUIRE(importedTrim().size() == 1);
	CHECK(importedTrim()[0].at("value") == 150.0);
	const std::string path = (dir.path() / "imported.dawproject").u8string();
	run(client, "project.save", {{"path", path}});
	run(client, "project.load", {{"path", path}});
	REQUIRE(importedTrim().size() == 1);
	CHECK(importedTrim()[0].at("value") == 150.0);
}

TEST_CASE("automationLane.set edits a volume lane's trim curve, which is saved with the project", "[unit]")
{
	Engine engine;
	Client client{engine};
	const ObjectId track =
		run(client, "track.add", {{"type", "audio"}, {"timeBase", "linear"}}).at("track").at("id").get<ObjectId>();
	const ObjectId lane = run(client, "automationLane.add", {{"track", track}, {"target", {{"type", "volume"}}}})
							  .at("lane")
							  .at("id")
							  .get<ObjectId>();
	run(client, "automationPoint.add", {{"lane", lane}, {"points", stepCurve()}});
	const Json set = run(client, "automationLane.set",
		{{"lane", lane}, {"trim", Json::array({{{"position", 48000}, {"value", -4.5}, {"shape", "linear"}}})}});
	REQUIRE(set.at("lane").at("trim").size() == 1);
	CHECK(set.at("lane").at("trim")[0].at("value") == -4.5);

	// Trim works for volume (reference manual p. 888), and within the range a change can have.
	const ObjectId pan = run(client, "automationLane.add", {{"track", track}, {"target", {{"type", "pan"}}}})
							 .at("lane")
							 .at("id")
							 .get<ObjectId>();
	CHECK_THAT(reject(client, "automationLane.set",
				   {{"lane", pan}, {"trim", Json::array({{{"position", 0}, {"value", 0.5}}})}}),
		ContainsSubstring("trim"));
	CHECK_THAT(reject(client, "automationLane.set",
				   {{"lane", lane}, {"trim", Json::array({{{"position", 0}, {"value", 1000.0}}})}}),
		ContainsSubstring("trim"));

	const gnubase::test::TempDir dir;
	const std::string path = (dir.path() / "trim.dawproject").u8string();
	run(client, "project.save", {{"path", path}});
	run(client, "project.load", {{"path", path}});
	Json reloaded;
	const Json lanes = run(client, "automationLane.list", {{"track", track}}).at("lanes");
	for (const Json& each : lanes)
		if (each.at("target").at("type") == "volume")
			reloaded = each;
	REQUIRE(reloaded.at("trim").size() == 1);
	CHECK(reloaded.at("trim")[0].at("position") == 48000);
	CHECK(reloaded.at("trim")[0].at("value") == -4.5);
	CHECK(reloaded.at("points").size() == 2);
}

TEST_CASE("a lane plays its curve with the trim curve added while the trim is kept apart", "[unit]")
{
	Project project = newProject();
	const ObjectId track = project.newId();
	const ObjectId channel = project.newId();
	project.trackById[track] = {
		track, TrackType::Audio, "Audio", "", gnubase::time::TimeBase::Linear, 0, channel, {}, {}, {}};
	project.tracks.push_back(track);
	project.channels[channel] = {channel, track, ChannelFormat::Stereo, 0, 0, {}, 0.0, 0.0};
	AutomationLane volume;
	volume.id = project.newId();
	volume.track = track;
	const auto linear = [](int64_t value) { return gnubase::time::Position{gnubase::time::TimeBase::Linear, value}; };
	volume.points[project.newId()] = {0, linear(0), -6.0, AutomationShape::Step, 0.0};
	volume.trim[project.newId()] = {0, linear(48000), 3.0, AutomationShape::Step, 0.0};
	project.automation[volume.id] = volume;
	const auto snapshot = compile(project, 1);
	const std::vector<RenderAutomationPoint>& points = snapshot->channels.at(0).automation.at(0).points;
	REQUIRE(points.size() == 2);
	CHECK(points[0].position == 0);
	CHECK(points[0].value == Approx(volumeGain(-6.0)));
	CHECK(points[1].position == 48000);
	CHECK(points[1].value == Approx(volumeGain(-3.0)));
}

TEST_CASE("a track's own trim mode trims its passes while trim is off for the others", "[integration]")
{
	TrimPass pass(stepCurve(), "onLeavingTrimMode");
	run(pass.client, "automation.set", {{"trim", false}});
	CHECK(run(pass.client, "track.set", {{"track", pass.track}, {"trimAutomation", true}})
			  .at("track")
			  .at("trimAutomation") == true);
	REQUIRE(waitPast(pass.client, 4800));
	pass.write(-3.0); // 3 dB above the step: a trim of +3 dB
	REQUIRE(waitPast(pass.client, 14400));
	run(pass.client, "automation.punchOut", {{"lane", pass.lane}});
	CHECK(pass.points().size() == 2); // the curve stays, the change is the trim curve
	const std::vector<Written> trim = pass.trim();
	REQUIRE(!trim.empty());
	CHECK(trim[0].value == 3.0);

	// On Leaving Trim Mode for the track (reference manual p. 894) freezes its trim curves, in track.set's undo step.
	run(pass.client, "transport.stop");
	run(pass.client, "track.set", {{"track", pass.track}, {"trimAutomation", false}});
	CHECK(pass.trim().empty());
	CHECK(valueAt(pass.points(), trim[0].position) == -3.0);
	run(pass.client, "history.undo");
	CHECK(pass.trim().size() == trim.size());
	CHECK(pass.points().size() == 2);
}

TEST_CASE("a track's trim mode is saved, and leaving trim mode freezes only the tracks that leave it", "[unit]")
{
	Engine engine;
	Client client{engine};
	const auto [first, firstLane] = volumeLane(client);
	const auto [second, secondLane] = volumeLane(client);
	setTrim(client, firstLane, 48000, -4.5);
	setTrim(client, secondLane, 48000, 3.0);
	CHECK(run(client, "project.get").at("tracks").at(0).at("trimAutomation") == false);
	const ObjectId marker = run(client, "track.add", {{"type", "marker"}}).at("track").at("id").get<ObjectId>();
	CHECK_THAT(reject(client, "track.set", {{"track", marker}, {"trimAutomation", true}}), ContainsSubstring("trim"));

	run(client, "automation.set", {{"trim", true}, {"freezeTrim", "onLeavingTrimMode"}});
	run(client, "track.set", {{"track", first}, {"trimAutomation", true}});
	// Trim switched off globally: the first track stays in trim mode of its own, so only the second one freezes.
	run(client, "automation.set", {{"trim", false}});
	CHECK(laneJson(client, firstLane).at("trim").size() == 1);
	CHECK(laneJson(client, secondLane).at("trim").empty());

	// Saved with the project.
	const gnubase::test::TempDir dir;
	const std::string path = (dir.path() / "tracktrim.dawproject").u8string();
	run(client, "project.save", {{"path", path}});
	run(client, "project.load", {{"path", path}});
	const Json tracks = run(client, "project.get").at("tracks");
	const auto trims = [&tracks](ObjectId id)
	{
		for (const Json& track : tracks)
			if (track.at("id") == id)
				return track.at("trimAutomation").get<bool>();
		FAIL("no track " << id);
	};
	CHECK(trims(first));
	CHECK(!trims(second));

	// The track leaving trim mode while trim is on globally stays in trim mode: nothing freezes.
	run(client, "automation.set", {{"trim", true}});
	run(client, "track.set", {{"track", first}, {"trimAutomation", false}});
	CHECK(laneJson(client, firstLane).at("trim").size() == 1);
	// With trim off globally, it leaves trim mode and freezes.
	run(client, "track.set", {{"track", first}, {"trimAutomation", true}});
	run(client, "automation.set", {{"trim", false}});
	CHECK(laneJson(client, firstLane).at("trim").size() == 1);
	run(client, "track.set", {{"track", first}, {"trimAutomation", false}});
	CHECK(laneJson(client, firstLane).at("trim").empty());
	CHECK(valueAt(laneJson(client, firstLane), 960000) == -22.5);
}

TEST_CASE(
	"a write-enabled track in trim mode adds no volume lane, while other parameters still get theirs", "[integration]")
{
	Engine engine;
	Client client{engine};
	run(client, "audio.setDevice", {{"blockSize", 64}});
	const Json added = run(client, "track.add", {{"type", "audio"}, {"timeBase", "linear"}}).at("track");
	const auto track = added.at("id").get<ObjectId>();
	const auto channel = added.at("channel").get<ObjectId>();
	run(client, "track.set", {{"track", track}, {"writeAutomation", true}});
	std::vector<std::string> expected{std::string("pan")};
	SECTION("in a trim mode of its own, with trim off globally")
	{
		run(client, "track.set", {{"track", track}, {"trimAutomation", true}});
	}
	SECTION("in trim mode globally")
	{
		run(client, "automation.set", {{"trim", true}});
	}
	SECTION("out of trim mode")
	{
		expected.emplace_back("volume");
	}
	run(client, "audio.start");
	run(client, "transport.play");
	run(client, "channel.set", {{"channel", channel}, {"volume", -3.0}, {"pan", 0.25}});
	run(client, "transport.stop");
	const Json listed = run(client, "automationLane.list", {{"track", track}});
	std::vector<std::string> targets;
	for (const Json& lane : listed.at("lanes"))
		targets.push_back(lane.at("target").at("type").get<std::string>());
	std::sort(targets.begin(), targets.end());
	CHECK(targets == expected);
}

// A trim curve is kept apart from the points until it is frozen, so an edit that cuts or moves the points would leave
// it trimming another part of the curve than the one it was written over: such an edit freezes the trim curve of the
// lanes it works on first, and what it cuts or moves is the curve the lane plays (#2485).
TEST_CASE("edits that cut or move a lane's points freeze its trim curve first", "[unit]")
{
	Engine engine;
	Client client{engine};
	const auto made = volumeLane(client); // -6 dB, and -18 dB from 960000
	const ObjectId track = made.first;
	const ObjectId lane = made.second;
	setTrim(client, lane, 48000, -4.5); // -10.5 dB from 48000, -22.5 dB from 960000
	const auto played = [&](int64_t position) { return valueAt(laneJson(client, lane), position); };
	const auto frozen = [&] { return laneJson(client, lane).at("trim").empty(); };
	// The curve's values went through the fader's gain: equal within a rounding error.
	const auto at = [&](int64_t position, double value)
	{
		const std::optional<double> found = played(position);
		return found && std::abs(*found - value) < 1e-9;
	};

	SECTION("Delete Automation in Range takes the trim curve out of the range with the points")
	{
		run(client, "automation.delete", {{"start", 24000}, {"end", 96000}});
		CHECK(frozen());
		CHECK(at(24000, -6.0));   // the value the curve arrives at the range with
		CHECK(at(96000, -10.5));  // the trimmed value it goes on with
		CHECK(!played(48000));    // the trim's own point went with the range
		CHECK(at(960000, -22.5)); // outside the range the curve plays as before
		run(client, "history.undo");
		CHECK(laneJson(client, lane).at("trim").size() == 1);
		CHECK(laneJson(client, lane).at("points").size() == 2);
	}

	SECTION("Delete Time closes the gap with the trim curve moving back with the points")
	{
		run(client, "range.delete", {{"start", 24000}, {"end", 96000}, {"tracks", {track}}, {"time", true}});
		CHECK(frozen());
		CHECK(at(960000 - 72000, -22.5));
		CHECK(at(24000, -10.5)); // the value the curve had at the end of the range, now at its start
	}

	SECTION("Insert Silence moves the trim curve later with the points")
	{
		run(client, "range.insertSilence", {{"start", 24000}, {"end", 96000}, {"tracks", {track}}});
		CHECK(frozen());
		CHECK(at(48000 + 72000, -10.5));
		CHECK(at(960000 + 72000, -22.5));
		CHECK(!played(48000));
	}

	SECTION("a lane of another track keeps its trim curve apart")
	{
		const auto [other, otherLane] = volumeLane(client);
		setTrim(client, otherLane, 48000, 3.0);
		run(client, "range.insertSilence", {{"start", 24000}, {"end", 96000}, {"tracks", {track}}});
		CHECK(laneJson(client, otherLane).at("trim").size() == 1);
		CHECK(other != track);
		CHECK(frozen());
	}

	SECTION("a part that automation follows takes the trim curve with it")
	{
		run(client, "automation.set", {{"followsEvents", true}});
		const ObjectId instrument = run(client, "track.add", {{"type", "instrument"}, {"timeBase", "linear"}})
										.at("track")
										.at("id")
										.get<ObjectId>();
		const ObjectId followed =
			run(client, "automationLane.add", {{"track", instrument}, {"target", {{"type", "volume"}}}})
				.at("lane")
				.at("id")
				.get<ObjectId>();
		run(client, "automationPoint.add",
			{{"lane", followed}, {"points", {{{"position", 60000}, {"value", -6.0}, {"shape", "step"}}}}});
		setTrim(client, followed, 60000, -3.0);
		const ObjectId part =
			run(client, "midiPart.add", {{"track", instrument}, {"position", 48000}, {"length", 48000}})
				.at("part")
				.at("id")
				.get<ObjectId>();
		run(client, "midiPart.set", {{"part", part}, {"position", 96000}});
		const Json moved = laneJson(client, followed);
		CHECK(moved.at("trim").empty());
		CHECK(std::abs(valueAt(moved, 108000).value_or(0.0) + 9.0) < 1e-9); // the trimmed value moved with the part
		CHECK(!valueAt(moved, 60000));
	}
}

// Edits that copy automation before they cut it take the curve the lane plays: what lands, pasted or moved, has the
// trim in it, and the lane's own trim curve is frozen where the range was cut (#2485).
TEST_CASE("range edits that copy automation keep the trim in what they paste", "[unit]")
{
	Engine engine;
	Client client{engine};
	const auto made = volumeLane(client); // -6 dB, and -18 dB from 960000
	const ObjectId track = made.first;
	const ObjectId lane = made.second;
	setTrim(client, lane, 48000, -4.5); // -10.5 dB from 48000
	const auto played = [&](int64_t position) { return valueAt(laneJson(client, lane), position); };
	const auto at = [&](int64_t position, double value)
	{
		const std::optional<double> found = played(position);
		return found && std::abs(*found - value) < 1e-9;
	};
	const Json range = {{"start", 96000}, {"end", 192000}, {"tracks", {track}}};

	SECTION("range.move within the track lands the trimmed values, and the lane's trim is frozen")
	{
		Json parameters = range;
		parameters["position"] = 480000;
		run(client, "range.move", parameters);
		CHECK(laneJson(client, lane).at("trim").empty());
		CHECK(at(480000, -10.5)); // not -6: the trim moved with the points
		CHECK(at(48000, -10.5));
		CHECK(at(960000, -22.5));
	}

	SECTION("range.cut and range.paste keep the values the lane played")
	{
		run(client, "range.cut", range);
		CHECK(laneJson(client, lane).at("trim").empty());
		run(client, "range.paste", {{"position", 480000}});
		CHECK(at(480000, -10.5));
		CHECK(at(48000, -10.5));
	}

	SECTION("range.copy and range.paste play what was copied: the landing lane's trim curve is frozen first")
	{
		run(client, "range.copy", range);
		CHECK(laneJson(client, lane).at("trim").size() == 1);
		run(client, "range.paste", {{"position", 480000}});
		CHECK(laneJson(client, lane).at("trim").empty());
		CHECK(std::abs(playedAt(laneJson(client, lane), 480000) + 10.5) < 1e-9);
		CHECK(std::abs(playedAt(laneJson(client, lane), 48000) + 10.5) < 1e-9);
		CHECK(std::abs(playedAt(laneJson(client, lane), 960000) + 22.5) < 1e-9);
	}

	SECTION("range.move with copy within the track plays what was copied")
	{
		Json parameters = range;
		parameters["position"] = 480000;
		parameters["copy"] = true;
		run(client, "range.move", parameters);
		CHECK(std::abs(playedAt(laneJson(client, lane), 480000) + 10.5) < 1e-9);
		CHECK(std::abs(playedAt(laneJson(client, lane), 96000) + 10.5) < 1e-9);
	}

	SECTION("range.paste onto another track's lane freezes that lane's trim curve and plays what was copied")
	{
		const auto [other, otherLane] = volumeLane(client); // -6 dB, and -18 dB from 960000
		setTrim(client, otherLane, 48000, 3.0);             // -3 dB from 48000
		run(client, "range.copy", range);
		run(client, "range.paste", {{"position", 480000}, {"track", other}});
		const Json pasted = laneJson(client, otherLane);
		CHECK(pasted.at("trim").empty());
		CHECK(std::abs(playedAt(pasted, 480000) + 10.5) < 1e-9);
		CHECK(std::abs(playedAt(pasted, 48000) + 3.0) < 1e-9); // what the lane played there stays
		CHECK(std::abs(playedAt(pasted, 960000) + 15.0) < 1e-9);
		CHECK(laneJson(client, lane).at("trim").size() == 1);
	}
}

// automation.copy and automation.paste take part in a trim curve as the range commands do (#2485).
TEST_CASE("automation.copy takes the trimmed curve, and automation.paste freezes the trim where it lands", "[unit]")
{
	Engine engine;
	Client client{engine};
	const auto made = volumeLane(client); // -6 dB, and -18 dB from 960000
	const ObjectId track = made.first;
	const ObjectId lane = made.second;
	setTrim(client, lane, 48000, -4.5); // -10.5 dB from 48000, -22.5 dB from 960000
	const auto plays = [&client](ObjectId which, int64_t position, double value)
	{ return std::abs(playedAt(laneJson(client, which), position) - value) < 1e-9; };
	if (GENERATE(true, false)) // Trim on or off: the paste replaces the curve either way
		run(client, "automation.set", {{"trim", true}});
	run(client, "automation.copy", {{"start", 96000}, {"end", 192000}});
	CHECK(laneJson(client, lane).at("trim").size() == 1); // a copy changes nothing

	SECTION("later on the same lane")
	{
		run(client, "automation.paste", {{"start", 480000}, {"end", 576000}});
		CHECK(laneJson(client, lane).at("trim").empty());
		CHECK(plays(lane, 480000, -10.5)); // not trimmed again
		CHECK(plays(lane, 48000, -10.5));  // the curve outside plays on as it did
		CHECK(plays(lane, 0, -6.0));
		CHECK(plays(lane, 960000, -22.5));
		run(client, "history.undo"); // one step
		CHECK(laneJson(client, lane).at("trim").size() == 1);
		CHECK(laneJson(client, lane).at("points").size() == 2);
	}

	SECTION("onto another track's lane with a trim curve of its own")
	{
		const auto [other, otherLane] = volumeLane(client);
		run(client, "automationLane.set",
			{{"lane", otherLane},
				{"trim", Json::array({{{"position", 48000}, {"value", 3.0}, {"shape", "step"}}})}}); // -3 dB from there
		run(client, "automation.paste", {{"start", 480000}, {"end", 576000}, {"tracks", {other}}});
		CHECK(laneJson(client, otherLane).at("trim").empty());
		CHECK(plays(otherLane, 480000, -10.5));
		CHECK(plays(otherLane, 48000, -3.0));
		CHECK(plays(otherLane, 960000, -15.0));
		CHECK(laneJson(client, lane).at("trim").size() == 1); // the source keeps its own
		CHECK(track != other);
	}
}

// The gap plays the value it is filled with, not that value trimmed (reference manual p. 889, #2485).
TEST_CASE("automation.fillGaps freezes the trim curve of the lanes it fills", "[unit]")
{
	Engine engine;
	Client client{engine};
	const auto made = volumeLane(client); // -6 dB, and -18 dB from 960000
	const ObjectId track = made.first;
	const ObjectId lane = made.second;
	run(client, "automationPoint.add",
		{{"lane", lane},
			{"points", {{{"position", 480000}, {"value", -6.0}, {"shape", "step"}, {"terminator", true}}}}});
	setTrim(client, lane, 48000, 3.0);                // -3 dB from 48000, -15 dB from 960000
	const ObjectId whole = volumeLane(client).second; // without a gap
	setTrim(client, whole, 48000, 3.0);
	const bool currentValue = GENERATE(true, false);

	CHECK(run(client, "automation.fillGaps", {{"currentValue", currentValue}}).at("gaps") == 1);
	const Json filled = laneJson(client, lane);
	CHECK(filled.at("trim").empty());
	CHECK(playedAt(filled, 0) == -6.0);
	CHECK(playedAt(filled, 48000) == -3.0);
	CHECK(playedAt(filled, 720000) == (currentValue ? 0.0 : -3.0)); // the fader's value, or the one before the gap
	CHECK(playedAt(filled, 960000) == -15.0);
	CHECK(laneJson(client, whole).at("trim").size() == 1);

	run(client, "history.undo"); // one step
	CHECK(laneJson(client, lane).at("trim").size() == 1);
	CHECK(laneJson(client, lane).at("points").size() == 3);

	// Without a gap to fill nothing changes, so nothing freezes.
	run(client, "automationPoint.remove",
		{{"lane", lane}, {"points", {laneJson(client, lane).at("points")[1].at("id")}}});
	const Json before = run(client, "project.revision");
	CHECK(run(client, "automation.fillGaps", {{"tracks", {track}}, {"currentValue", currentValue}}).at("gaps") == 0);
	CHECK(laneJson(client, lane).at("trim").size() == 1);
	CHECK(run(client, "project.revision") == before);
}

// A lane that froze is announced even where the edit then changes nothing else (#2485).
TEST_CASE("a freeze is announced where the edit finds nothing to change", "[unit]")
{
	Engine engine;
	Client client{engine};
	const auto [track, lane] = volumeLane(client); // its last point is at 960000
	setTrim(client, lane, 48000, -4.5);
	std::mutex mutex;
	std::vector<Json> changed;
	const Listener listener{engine, [&](const Event& event)
		{
			if (event.name == "automationLane.changed")
			{
				const std::scoped_lock lock(mutex);
				changed.push_back(event.data.at("lane"));
			}
		}};
	run(client, "range.insertSilence", {{"start", 2400000}, {"end", 2448000}, {"tracks", {track}}});
	CHECK(laneJson(client, lane).at("trim").empty());
	const std::scoped_lock lock(mutex);
	REQUIRE(!changed.empty());
	CHECK(changed.back().at("id") == lane);
	CHECK(changed.back().at("trim").empty());
}

TEST_CASE(
	"a freeze that follows a moved part is announced even when the lane has no point in the range (#2485)", "[unit]")
{
	Engine engine;
	Client client{engine};
	run(client, "automation.set", {{"followsEvents", true}});
	const ObjectId track =
		run(client, "track.add", {{"type", "instrument"}, {"timeBase", "linear"}}).at("track").at("id").get<ObjectId>();
	const ObjectId lane = run(client, "automationLane.add", {{"track", track}, {"target", {{"type", "volume"}}}})
							  .at("lane")
							  .at("id")
							  .get<ObjectId>();
	run(client, "automationPoint.add",
		{{"lane", lane},
			{"points",
				{{{"position", 0}, {"value", -6.0}, {"shape", "step"}},
					{{"position", 48000}, {"value", -6.0}, {"shape", "step"}}}}});
	run(client, "automationLane.set",
		{{"lane", lane},
			{"trim",
				Json::array({{{"position", 0}, {"value", -3.0}, {"shape", "step"}},
					{{"position", 20000}, {"value", -3.0}, {"shape", "step"}},
					{{"position", 40000}, {"value", -3.0}, {"shape", "step"}}})}});
	const ObjectId part = run(client, "midiPart.add", {{"track", track}, {"position", 15000}, {"length", 10000}})
							  .at("part")
							  .at("id")
							  .get<ObjectId>();
	std::mutex mutex;
	std::vector<Json> changed;
	const Listener listener{engine, [&](const Event& event)
		{
			if (event.name == "automationLane.changed")
			{
				const std::scoped_lock lock(mutex);
				changed.push_back(event.data.at("lane"));
			}
		}};
	run(client, "midiPart.set", {{"part", part}, {"position", 96000}});
	const Json frozen = laneJson(client, lane);
	CHECK(frozen.at("trim").empty());
	// The frozen curve has no point in the range the part covered, 15000 to 25000.
	for (const Json& point : frozen.at("points"))
		CHECK((point.at("position").get<int64_t>() < 15000 || point.at("position").get<int64_t>() >= 25000));
	const std::scoped_lock lock(mutex);
	REQUIRE(!changed.empty());
	CHECK(changed.back().at("id") == lane);
	CHECK(changed.back().at("trim").empty());
}

TEST_CASE("importing tracks at another position or a range freezes their trim curves (#2485)", "[unit]")
{
	Engine engine;
	Client client{engine};
	const gnubase::test::TempDir dir;
	const std::string archive = (dir.path() / "trimmed.dawproject").u8string();
	const auto [track, lane] = volumeLane(client);
	setTrim(client, lane, 48000, -4.5); // -6 dB, -10.5 dB from 48000, -22.5 dB from 960000
	run(client, "track.export", {{"tracks", {track}}, {"path", archive}});
	run(client, "project.new");
	const auto imported = [&client]()
	{
		const Json lanes = run(client, "automationLane.list").at("lanes");
		REQUIRE(lanes.size() == 1);
		return lanes[0];
	};

	SECTION("at the cursor the trim curve moves with the points")
	{
		run(client, "transport.locate", {{"position", 24000}});
		run(client, "track.import", {{"path", archive}, {"position", "cursor"}});
		CHECK(imported().at("trim").empty());
		CHECK(valueAt(imported(), 24000) == -6.0);
		CHECK(valueAt(imported(), 72000) == -10.5);
		CHECK(valueAt(imported(), 984000) == -22.5);
	}

	SECTION("a range keeps the trimmed points that start in it")
	{
		run(client, "track.import", {{"path", archive}, {"range", {{"start", 0}, {"end", 500000}}}});
		CHECK(imported().at("trim").empty());
		CHECK(imported().at("points").size() == 2);
		CHECK(valueAt(imported(), 48000) == -10.5);
	}

	SECTION("without either the trim curve stays apart")
	{
		run(client, "track.import", {{"path", archive}});
		CHECK(imported().at("trim").size() == 1);
	}
}

TEST_CASE("the automationPoint commands edit the trim curve while Trim is on (p. 888)", "[unit]")
{
	Engine engine;
	Client client{engine};
	const auto made = volumeLane(client);
	const ObjectId track = made.first;
	const ObjectId lane = made.second;
	const Json step = {{"position", 48000}, {"value", -4.5}, {"shape", "step"}};
	const auto laneNow = [&] { return laneJson(client, lane); };

	SECTION("with Trim off they edit the points")
	{
		run(client, "automationPoint.add", {{"lane", lane}, {"points", {step}}});
		CHECK(laneNow().at("points").size() == 3);
		CHECK(laneNow().at("trim").empty());
	}

	SECTION("with a track's own Trim on, or automation.set's, they edit the trim curve and leave the points")
	{
		if (GENERATE(true, false))
			run(client, "track.set", {{"track", track}, {"trimAutomation", true}});
		else
			run(client, "automation.set", {{"trim", true}});
		const Json added = run(client, "automationPoint.add", {{"lane", lane}, {"points", {step}}}).at("points");
		REQUIRE(added.size() == 1);
		CHECK(laneNow().at("points").size() == 2);
		REQUIRE(laneNow().at("trim").size() == 1);
		CHECK(laneNow().at("trim")[0].at("id") == added[0].at("id"));
		CHECK(laneNow().at("trim")[0].at("value") == -4.5);

		run(client, "automationPoint.set", {{"lane", lane}, {"points", {{{"id", added[0].at("id")}, {"value", 3.0}}}}});
		CHECK(laneNow().at("trim")[0].at("value") == 3.0);
		CHECK(laneNow().at("points")[0].at("value") == -6.0);
		// A trim curve's values are changes: as far as the target's whole range either way, not its values.
		CHECK_THAT(
			reject(client, "automationPoint.add", {{"lane", lane}, {"points", {{{"position", 0}, {"value", 200.0}}}}}),
			ContainsSubstring("value must be from"));

		// Its points are not the lane's, and the other way round.
		const ObjectId own = laneNow().at("points")[0].at("id").get<ObjectId>();
		CHECK_THAT(reject(client, "automationPoint.remove", {{"lane", lane}, {"points", {own}}}),
			ContainsSubstring("no trim point"));
		run(client, "automationPoint.remove", {{"lane", lane}, {"points", {added[0].at("id")}}});
		CHECK(laneNow().at("trim").empty());
		CHECK(laneNow().at("points").size() == 2);

		// trim false says it either way.
		run(client, "automationPoint.add", {{"lane", lane}, {"points", {step}}, {"trim", false}});
		CHECK(laneNow().at("points").size() == 3);
		CHECK(laneNow().at("trim").empty());

		// One undo step each.
		run(client, "history.undo");
		CHECK(laneNow().at("points").size() == 2);
	}

	SECTION("trim true edits the trim curve with Trim off, on volume and cue send level lanes only")
	{
		run(client, "automationPoint.add", {{"lane", lane}, {"points", {step}}, {"trim", true}});
		CHECK(laneNow().at("trim").size() == 1);
		CHECK(laneNow().at("points").size() == 2);
		const ObjectId pan = run(client, "automationLane.add", {{"track", track}, {"target", {{"type", "pan"}}}})
								 .at("lane")
								 .at("id")
								 .get<ObjectId>();
		CHECK_THAT(reject(client, "automationPoint.add", {{"lane", pan}, {"points", {step}}, {"trim", true}}),
			ContainsSubstring("only volume and cue send level lanes have a trim curve"));
		// Trim mode leaves the other lanes' editing alone.
		run(client, "automation.set", {{"trim", true}});
		run(client, "automationPoint.add", {{"lane", pan}, {"points", {{{"position", 0}, {"value", 0.5}}}}});
		CHECK(laneJson(client, pan).at("points").size() == 1);
	}
}
