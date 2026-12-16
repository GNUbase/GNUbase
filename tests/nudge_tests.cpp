// SPDX-License-Identifier: GPL-3.0-or-later
// The nudge grid (#2206, reference manual pp. 62, 258, 267): the snap grid that the nudge commands use. Link to Grid
// takes the snap grid's step, Link to Primary Time Format the primary time format's, and with both off a time format
// and a value of its own. The project keeps the settings beside its snap settings; the nudge.* commands read and
// change them. tests/eventediting_tests.cpp and tests/inspector_tests.cpp nudge through the event display.
#include "engine/document/document.h"
#include "engine/document/nudge.h"
#include "engine/document/snap.h"
#include "engine/engine.h"
#include "testutils/testutils.h"

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <mutex>
#include <string>
#include <utility>
#include <vector>

using Catch::Matchers::ContainsSubstring;
using namespace gnubase;
using engine::GridFormat;
using engine::GridType;
using engine::Json;
using engine::NudgeGridSource;

namespace
{
	// The step of each time format, by default.
	Json defaultGrids()
	{
		return {{"barsBeats", "bar"}, {"seconds", "100ms"}, {"timecode", "frame"}, {"samples", "100samples"},
			{"userFrames", "frame"}};
	}

	struct Fixture
	{
		Json call(const std::string& command, const Json& parameters = Json::object())
		{
			const engine::Result result = client.call(command, parameters);
			INFO(command << ": " << result.error);
			REQUIRE(result.ok());
			return result.value;
		}

		std::string fails(const std::string& command, const Json& parameters)
		{
			const engine::Result result = client.call(command, parameters);
			REQUIRE(!result.ok());
			return result.error;
		}

		engine::Engine engine;
		engine::Client client{engine};
	};
}

TEST_CASE("nudge.get gives the nudge grid's settings, Link to Grid by default", "[unit]")
{
	Fixture f;
	CHECK(f.call("nudge.get") ==
		Json{{"linkToGrid", true}, {"linkToPrimaryTimeFormat", false}, {"format", "barsBeats"},
			{"grids", defaultGrids()}});
	CHECK(f.call("project.get").at("nudge") == f.call("nudge.get"));
}

TEST_CASE("nudge.set links the nudge grid to the snap grid, the primary time format or its own", "[unit]")
{
	Fixture f;
	std::mutex mutex;
	std::vector<Json> changes;
	const engine::Listener listener(f.engine,
		[&](const engine::Event& event)
		{
			const std::scoped_lock lock(mutex);
			if (event.name == "nudge.changed")
				changes.push_back(event.data);
		});
	const auto settings = [](bool grid, bool primary, const char* format, Json grids)
	{
		return Json{{"linkToGrid", grid}, {"linkToPrimaryTimeFormat", primary}, {"format", format},
			{"grids", std::move(grids)}};
	};

	// Link to Primary Time Format takes Link to Grid's place, and back.
	CHECK(
		f.call("nudge.set", {{"linkToPrimaryTimeFormat", true}}) == settings(false, true, "barsBeats", defaultGrids()));
	CHECK(f.call("nudge.set", {{"linkToGrid", true}}) == settings(true, false, "barsBeats", defaultGrids()));
	// Both off leave it a time format and a value of its own; deactivating the link in use does that too.
	CHECK(f.call("nudge.set", {{"linkToGrid", false}}) == settings(false, false, "barsBeats", defaultGrids()));
	CHECK(
		f.call("nudge.set", {{"linkToPrimaryTimeFormat", true}}) == settings(false, true, "barsBeats", defaultGrids()));
	CHECK(f.call("nudge.set", {{"linkToPrimaryTimeFormat", false}}) ==
		settings(false, false, "barsBeats", defaultGrids()));
	// The link that isn't in use stays as it is.
	f.call("nudge.set", {{"linkToGrid", true}});
	CHECK(f.call("nudge.set", {{"linkToPrimaryTimeFormat", false}}) ==
		settings(true, false, "barsBeats", defaultGrids()));
	CHECK(f.call("nudge.set", {{"linkToGrid", false}, {"linkToPrimaryTimeFormat", false}}) ==
		settings(false, false, "barsBeats", defaultGrids()));

	// Its own format and the step of each format; what isn't given stays.
	CHECK(f.call("nudge.set", {{"format", "seconds"}}) == settings(false, false, "seconds", defaultGrids()));
	Json grids = defaultGrids();
	grids["seconds"] = "10ms";
	CHECK(f.call("nudge.set", {{"grid", "10ms"}}) == settings(false, false, "seconds", grids));
	grids["samples"] = "10samples";
	CHECK(f.call("nudge.set", {{"grids", {{"samples", "10samples"}}}}) == settings(false, false, "seconds", grids));
	CHECK(f.call("nudge.set", {{"format", "samples"}, {"grid", "44100samples"}}).at("grids").at("samples") ==
		"44100samples");
	{
		const std::scoped_lock lock(mutex);
		REQUIRE(changes.size() == 11); // the link that isn't in use changes nothing and announces nothing
		CHECK(changes.back().at("format") == "samples");
	}

	// A command that fails changes nothing, and takes nothing it doesn't know.
	const Json before = f.call("nudge.get");
	CHECK_THAT(f.fails("nudge.set", {{"linkToGrid", true}, {"linkToPrimaryTimeFormat", true}}),
		ContainsSubstring("Link to Grid"));
	CHECK(!f.client.call("nudge.set", {{"grid", "adaptToZoom"}}).ok()); // the view chooses it, not the nudge grid
	CHECK_THAT(f.fails("nudge.set", {{"format", "seconds"}, {"grid", "bar"}}), ContainsSubstring("seconds"));
	CHECK_THAT(
		f.fails("nudge.set", {{"format", "seconds"}, {"grids", {{"samples", "frame"}}}}), ContainsSubstring("samples"));
	CHECK(!f.client.call("nudge.set", {{"format", "feet"}}).ok());
	CHECK(!f.client.call("nudge.set", {{"grid", "feet"}}).ok());
	CHECK(f.call("nudge.get") == before);
}

TEST_CASE("the nudge grid follows the snap grid, the primary time format or its own", "[unit]")
{
	engine::SnapSettings snap;
	snap.format = GridFormat::Seconds;
	snap.setGrid(GridType::Ms10);
	engine::NudgeSettings settings;
	// Link to Grid, the default: the snap grid's, whatever the primary time format is.
	CHECK(engine::nudgeFormat(settings, snap, GridFormat::Timecode) == GridFormat::Seconds);
	CHECK(engine::nudgeGrid(settings, snap, GridFormat::Timecode) == GridType::Ms10);
	snap.setGrid(GridType::Ms1000);
	CHECK(engine::nudgeGrid(settings, snap, GridFormat::Timecode) == GridType::Ms1000);

	// Link to Primary Time Format: the primary's, with the step width that format keeps.
	settings.source = NudgeGridSource::PrimaryTimeFormat;
	settings.setGrid(GridFormat::Timecode, GridType::HalfFrame);
	CHECK(engine::nudgeFormat(settings, snap, GridFormat::Timecode) == GridFormat::Timecode);
	CHECK(engine::nudgeGrid(settings, snap, GridFormat::Timecode) == GridType::HalfFrame);
	CHECK(engine::nudgeFormat(settings, snap, GridFormat::BarsBeats) == GridFormat::BarsBeats);
	CHECK(engine::nudgeGrid(settings, snap, GridFormat::BarsBeats) == GridType::Bar);

	// With both off, its own format and value.
	settings.source = NudgeGridSource::Own;
	settings.format = GridFormat::Samples;
	settings.setGrid(GridFormat::Samples, GridType::Samples10);
	CHECK(engine::nudgeFormat(settings, snap, GridFormat::Timecode) == GridFormat::Samples);
	CHECK(engine::nudgeGrid(settings, snap, GridFormat::Timecode) == GridType::Samples10);
}

TEST_CASE("nudge settings from a file leave out what this build can't nudge by", "[unit]")
{
	// Adapt to zoom has no view to follow, a step that isn't its format's and a format this build doesn't know are
	// left out, and the rest of the settings load.
	engine::NudgeSettings settings;
	settings.format = GridFormat::Seconds;
	settings.setGrid(GridFormat::Seconds, GridType::Ms10);
	engine::NudgeSettings loaded;
	loaded.source = NudgeGridSource::PrimaryTimeFormat;
	loaded.format = GridFormat::Seconds;
	loaded.setGrid(GridFormat::Seconds, GridType::Ms10);
	CHECK(
		engine::nudgeSettingsFrom({{"linkToGrid", false}, {"linkToPrimaryTimeFormat", true}, {"format", "feet"},
									  {"grids", {{"barsBeats", "adaptToZoom"}, {"seconds", "frame"}, {"feet", "bar"}}}},
			settings, true) == loaded);
	// The settings are as they were when nothing of what a command names is known.
	CHECK_THROWS_AS(engine::nudgeSettingsFrom({{"format", "feet"}}, settings), std::invalid_argument);
	CHECK_THROWS_AS(engine::nudgeSettingsFrom({{"grids", {{"seconds", "frame"}}}}, settings), std::invalid_argument);
	CHECK_THROWS_AS(engine::nudgeSettingsFrom({{"grid", "adaptToZoom"}}, settings), std::invalid_argument);
}

TEST_CASE("the nudge grid is saved with the project and no undo step", "[unit]")
{
	Fixture f;
	std::mutex mutex;
	std::vector<Json> changes;
	const engine::Listener listener(f.engine,
		[&](const engine::Event& event)
		{
			const std::scoped_lock lock(mutex);
			if (event.name == "nudge.changed")
				changes.push_back(event.data);
		});
	// Linked to the primary time format, which the project keeps (project.set): the settings hold its own format and
	// the step of each format, and the nudge grid follows the project's time format beside them.
	f.call("project.set", {{"timeFormat", "seconds"}});
	CHECK(f.call("nudge.set", {{"linkToPrimaryTimeFormat", true}, {"format", "samples"}, {"grid", "10samples"}})
			  .at("format") == "samples");
	CHECK(f.call("project.get").at("timeFormat") == "seconds");

	// An undo step of the project's own takes nothing of it back.
	f.call("track.add", {{"type", "midi"}});
	f.call("history.undo");
	CHECK(f.call("project.get").at("tracks").empty());
	CHECK(f.call("nudge.get").at("grids").at("samples") == "10samples");
	CHECK(f.call("nudge.get").at("linkToPrimaryTimeFormat") == true);

	// Saved with the project, and loaded again; a new project has the defaults.
	const test::TempDir dir;
	const std::string file = (dir.path() / "nudge.dawproject").u8string();
	f.call("project.save", {{"path", file}});
	f.call("project.new");
	CHECK(f.call("nudge.get").at("linkToGrid") == true);
	f.call("project.load", {{"path", file}});
	CHECK(f.call("nudge.get").at("format") == "samples");
	CHECK(f.call("nudge.get").at("grids").at("samples") == "10samples");
	CHECK(f.call("nudge.get").at("linkToPrimaryTimeFormat") == true);
	{
		const std::scoped_lock lock(mutex);
		CHECK(!changes.empty());
	}
}

// #1258: a set that gives the project the nudge settings it has changes nothing: no event, no revision, no history.
TEST_CASE("nudge.set with the settings the project has changes nothing", "[unit]")
{
	Fixture f;
	std::mutex mutex;
	int changes = 0;
	const engine::Listener listener(f.engine,
		[&](const engine::Event& event)
		{
			const std::scoped_lock lock(mutex);
			if (event.name == "nudge.changed")
				++changes;
		});
	const Json set = {
		{"linkToGrid", false}, {"linkToPrimaryTimeFormat", false}, {"format", "seconds"}, {"grid", "10ms"}};
	const Json result = f.call("nudge.set", set);
	const auto revision = [&f] { return f.call("project.revision").at("revision").get<uint64_t>(); };
	const uint64_t first = revision();
	const Json history = f.call("history.get");
	int count = 0;
	{
		const std::scoped_lock lock(mutex);
		count = changes;
	}

	CHECK(f.call("nudge.set", set) == result);
	CHECK(f.call("nudge.set", {{"format", "seconds"}}) == result);
	CHECK(f.call("nudge.set", {{"grid", "10ms"}}) == result);
	CHECK(f.call("nudge.set", Json::object()) == result);
	CHECK(revision() == first);
	CHECK(f.call("history.get").at("position") == history.at("position"));
	{
		const std::scoped_lock lock(mutex);
		CHECK(changes == count);
	}

	// A change still advances the revision and announces it.
	f.call("nudge.set", {{"linkToGrid", true}});
	CHECK(revision() == first + 1);
	{
		const std::scoped_lock lock(mutex);
		CHECK(changes == count + 1);
	}
}
