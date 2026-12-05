// SPDX-License-Identifier: GPL-3.0-or-later
// Trim mode (#122, reference manual p. 888): a write pass in trim mode raises or lowers the volume curve of a
// previous pass by the change, keeping its shape.
#include "engine/document/automationtrim.h"
#include "engine/engine.h"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

using namespace gnubase::engine;
using Catch::Approx;

namespace
{
	Json run(Client& client, const std::string& command, Json parameters = Json::object())
	{
		const Result result = client.call(command, std::move(parameters));
		INFO(command << " failed: " << result.error);
		REQUIRE(result.ok());
		return result.value;
	}

	// Waits until the transport has played past a position; false after five seconds.
	bool waitPast(Client& client, int64_t past)
	{
		const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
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
		int64_t position = 0;
		double value = 0.0;
		std::string shape;
	};

	// A write pass in trim mode: the dummy device running, an audio track with a write-enabled volume lane whose
	// points the test gives, playing.
	struct TrimPass
	{
		Engine engine;
		Client client{engine};
		ObjectId track = 0;
		ObjectId channel = 0;
		ObjectId lane = 0;

		explicit TrimPass(const Json& points)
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
			run(client, "automation.set", {{"trim", true}});
			run(client, "audio.start");
			run(client, "transport.play");
		}
		~TrimPass() { run(client, "transport.stop"); }

		void write(double decibels) { run(client, "channel.set", {{"channel", channel}, {"volume", decibels}}); }

		std::vector<Written> points()
		{
			std::vector<Written> list;
			const Json listed = run(client, "automationLane.list", {{"track", track}});
			for (const Json& each : listed.at("lanes"))
				if (each.at("id").get<ObjectId>() == lane)
					for (const Json& point : each.at("points"))
						list.push_back({point.at("position").get<int64_t>(), point.at("value").get<double>(),
							point.at("shape").get<std::string>()});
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

	SECTION("gaps stay gaps, and a bent segment becomes eight straight pieces")
	{
		AutomationPoint bent = point(0, -6.0, AutomationShape::Curve);
		bent.curve = 0.5;
		const auto points = curve(
			{bent, point(800, -12.0, AutomationShape::Linear, true), point(2000, -20.0, AutomationShape::Linear)});
		const auto trim = curve({point(0, 1.0, AutomationShape::Step), point(1500, 5.0, AutomationShape::Step)});
		const std::vector<AutomationPoint> result = trimmedCurve(points, trim, false, -144.0, 6.0);
		// The trim starts at 0: there the curve arrives from before at its own value, then jumps.
		REQUIRE(result.size() == 11); // 0 twice, seven pieces, the terminator at 800, 2000; nothing at 1500 in the gap
		CHECK(result[0].value == -6.0);
		CHECK(result[1].position.value == 0);
		CHECK(result[1].value == -5.0);
		CHECK(result[2].position.value == 100);
		CHECK(result[2].shape == AutomationShape::Linear);
		CHECK(result[9].position.value == 800);
		CHECK(result[9].value == -11.0);
		CHECK(result[9].terminator);
		CHECK(result[10].position.value == 2000);
		CHECK(result[10].value == -15.0);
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
