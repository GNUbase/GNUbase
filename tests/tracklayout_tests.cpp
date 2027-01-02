// SPDX-License-Identifier: GPL-3.0-or-later
// Track heights and fold states in the engine (#491, docs/features/track-list.md): trackLayout.get and
// trackLayout.set keep them with the project, saved with it, not as undo steps, and a file's values are checked.
#include "engine/document/serialize.h"
#include "engine/engine.h"
#include "testutils/testutils.h"

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <cmath>
#include <limits>
#include <map>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

using Catch::Matchers::ContainsSubstring;
using namespace gnubase;
using engine::Json;

namespace
{
	struct Fixture
	{
		Json call(const std::string& command, Json parameters = Json::object())
		{
			const engine::Result result = client.call(command, std::move(parameters));
			INFO(command << " failed: " << result.error);
			REQUIRE(result.ok());
			return result.value;
		}

		std::string fails(const std::string& command, Json parameters)
		{
			const engine::Result result = client.call(command, std::move(parameters));
			REQUIRE(!result.ok());
			return result.error;
		}

		uint64_t track(const std::string& type)
		{
			return call("track.add", {{"type", type}}).at("track").at("id").get<uint64_t>();
		}

		Json layout() { return call("trackLayout.get"); }

		engine::Engine engine;
		engine::Client client{engine};
	};

	Json height(uint64_t track, double dp)
	{
		return {{"track", track}, {"height", dp}};
	}
}

TEST_CASE("track heights and folded folders are kept with the project, saved with it but not undo steps", "[unit]")
{
	Fixture f;
	std::mutex mutex;
	std::vector<Json> changes;
	const engine::Listener listener(f.engine,
		[&](const engine::Event& event)
		{
			const std::scoped_lock lock(mutex);
			if (event.name == "trackLayout.changed")
				changes.push_back(event.data);
		});
	CHECK(f.layout() == Json{{"heights", Json::array()}, {"folded", Json::array()}});
	const uint64_t folder = f.track("folder");
	const uint64_t audio = f.track("audio");
	const uint64_t other = f.track("folder");

	// Heights by track, those given change and the others stay; folded replaces the folded folders.
	CHECK(f.call("trackLayout.set", {{"heights", {height(audio, 80.0)}}, {"folded", {folder}}}) ==
		Json{{"heights", {height(audio, 80.0)}}, {"folded", {folder}}});
	CHECK(f.call("trackLayout.set", {{"heights", {height(folder, 30.0)}}}) ==
		Json{{"heights", {height(folder, 30.0), height(audio, 80.0)}}, {"folded", {folder}}});
	{
		const std::scoped_lock lock(mutex);
		REQUIRE(changes.size() == 2);
		CHECK(changes[1] == f.layout());
	}
	CHECK(f.call("project.get").at("trackLayout") == f.layout());

	// Unknown tracks, folded tracks that aren't folders and heights out of range are refused.
	CHECK_THAT(f.fails("trackLayout.set", {{"heights", {height(9999, 50.0)}}}), ContainsSubstring("no track"));
	CHECK_THAT(f.fails("trackLayout.set", {{"folded", {audio}}}), ContainsSubstring("not a folder"));
	CHECK(!f.client.call("trackLayout.set", {{"heights", {height(audio, 10.0)}}}).ok());
	CHECK(f.layout().at("folded") == Json{folder});

	// Not undo steps: a set leaves the history where it is, so undo right after it takes back the last folder, which
	// then leaves the layout, and redo brings it back.
	const Json history = f.call("history.get").at("position");
	f.call("trackLayout.set", {{"folded", {folder, other}}, {"heights", {height(other, 100.0)}}});
	CHECK(f.call("history.get").at("position") == history);
	f.call("history.undo");
	CHECK(f.call("project.get").at("tracks").size() == 2);
	CHECK(f.layout() == Json{{"heights", {height(folder, 30.0), height(audio, 80.0)}}, {"folded", {folder}}});
	f.call("history.redo");
	CHECK(f.layout().at("folded") == Json{folder, other});

	// Saved with the project and loaded again; a new project starts without.
	const test::TempDir dir;
	const std::string file = (dir.path() / "layout.dawproject").u8string();
	f.call("project.save", {{"path", file}});
	f.call("project.new");
	CHECK(f.layout() == Json{{"heights", Json::array()}, {"folded", Json::array()}});
	f.call("project.load", {{"path", file}});
	CHECK(f.layout() ==
		Json{{"heights", {height(folder, 30.0), height(audio, 80.0), height(other, 100.0)}},
			{"folded", {folder, other}}});
}

TEST_CASE("track heights from a file are kept in range and folded tracks that aren't folders are left out", "[unit]")
{
	Fixture f;
	const uint64_t folder = f.track("folder");
	const uint64_t audio = f.track("audio");
	const uint64_t midi = f.track("midi");
	const test::TempDir dir;
	const std::string file = (dir.path() / "layout.dawproject").u8string();
	f.call("trackLayout.set", {{"heights", {height(folder, 50.0)}}, {"folded", {folder}}});
	f.call("project.save", {{"path", file}});

	// A hand-edited file: heights below and above the range, one that isn't a number and ones of tracks that aren't
	// there, and folded an audio track, an unknown track and an id that isn't one.
	std::map<std::string, std::string> entries = test::readZip(file);
	Json extension = Json::parse(entries.at("gnubase.json"));
	Json& layout = extension.at("project").at("trackLayout");
	layout["heights"] = {height(folder, 1.0), height(audio, 1e9), {{"track", midi}, {"height", "tall"}},
		{{"track", -1}, {"height", 50.0}}, height(9999, 50.0)};
	layout["folded"] = {audio, folder, 9999, "x", folder};
	entries["gnubase.json"] = extension.dump();
	test::writeZip(file, entries);

	f.call("project.load", {{"path", file}});
	const Json expected = {{"heights", {height(folder, 20.0), height(audio, 400.0)}}, {"folded", {folder}}};
	CHECK(f.layout() == expected);
	CHECK(f.call("project.get").at("trackLayout") == expected);
}

// #1131: the engine keeps a removed track's height and fold state for undo, which brings the track back, so the
// clients hear of the layout then.
TEST_CASE("undo and redo announce the layout when a track with a height or fold state comes back or goes", "[unit]")
{
	Fixture f;
	std::mutex mutex;
	std::vector<Json> changes;
	const engine::Listener listener(f.engine,
		[&](const engine::Event& event)
		{
			const std::scoped_lock lock(mutex);
			if (event.name == "trackLayout.changed")
				changes.push_back(event.data);
		});
	const auto announced = [&]
	{
		const std::scoped_lock lock(mutex);
		return changes;
	};
	const auto forget = [&]
	{
		const std::scoped_lock lock(mutex);
		changes.clear();
	};
	const uint64_t folder = f.track("folder");
	const uint64_t audio = f.track("audio");
	const uint64_t plain = f.track("audio");
	f.call("trackLayout.set", {{"heights", {height(audio, 80.0)}}, {"folded", {folder}}});
	const Json full = f.layout();

	// Removing the folder leaves it out of the layout, without a set, and its state stays for undo.
	f.call("track.remove", {{"track", folder}});
	const Json without = f.layout();
	CHECK(without == Json{{"heights", {height(audio, 80.0)}}, {"folded", Json::array()}});
	forget();
	f.call("history.undo");
	REQUIRE(announced().size() == 1);
	CHECK(announced()[0] == full);
	CHECK(f.layout() == full);

	// And redo takes it away again.
	forget();
	f.call("history.redo");
	REQUIRE(announced().size() == 1);
	CHECK(announced()[0] == without);

	// A step that changes none announces nothing, and several steps at once announce the layout once.
	f.call("track.set", {{"track", plain}, {"name", "Other"}});
	forget();
	f.call("history.undo");
	f.call("history.redo");
	CHECK(announced().empty());
	f.call("history.undo", {{"steps", 2}});
	REQUIRE(announced().size() == 1);
	CHECK(announced()[0] == full);
	forget();
	f.call("history.redo", {{"steps", 2}});
	REQUIRE(announced().size() == 1);
	CHECK(announced()[0] == without);
}

// #1131: a set that changes nothing is no change of the project: the revision stays, so the project doesn't count as
// modified, and nothing is announced.
TEST_CASE("trackLayout.set with the layout the project has changes nothing", "[unit]")
{
	Fixture f;
	std::mutex mutex;
	int changes = 0;
	const engine::Listener listener(f.engine,
		[&](const engine::Event& event)
		{
			const std::scoped_lock lock(mutex);
			if (event.name == "trackLayout.changed")
				++changes;
		});
	const uint64_t folder = f.track("folder");
	const uint64_t audio = f.track("audio");
	const auto revision = [&f] { return f.call("project.revision").at("revision").get<uint64_t>(); };
	const Json set = {{"heights", {height(audio, 80.0)}}, {"folded", {folder}}};
	const Json layout = f.call("trackLayout.set", set);
	const uint64_t first = revision();
	{
		const std::scoped_lock lock(mutex);
		CHECK(changes == 1);
	}

	// The same layout again, its parts, and an empty set return it, and change nothing.
	CHECK(f.call("trackLayout.set", set) == layout);
	CHECK(f.call("trackLayout.set", {{"heights", {height(audio, 80.0)}}}) == layout);
	CHECK(f.call("trackLayout.set", {{"folded", {folder}}}) == layout);
	CHECK(f.call("trackLayout.set", Json::object()) == layout);
	CHECK(revision() == first);
	{
		const std::scoped_lock lock(mutex);
		CHECK(changes == 1);
	}

	// A change still advances it, announces it and is saved: a height, and a folded folder less.
	f.call("trackLayout.set", {{"heights", {height(audio, 81.0)}}});
	CHECK(revision() == first + 1);
	f.call("trackLayout.set", {{"folded", Json::array()}});
	CHECK(revision() == first + 2);
	{
		const std::scoped_lock lock(mutex);
		CHECK(changes == 3);
	}
}

// #1131: in-process clients, such as Lua's 0/0, can send a NaN, which no comparison with the range catches.
TEST_CASE("trackLayout.set refuses a height that is not a number", "[unit]")
{
	Fixture f;
	const uint64_t audio = f.track("audio");
	CHECK_THAT(f.fails("trackLayout.set", {{"heights", {height(audio, std::numeric_limits<double>::quiet_NaN())}}}),
		ContainsSubstring("must be at least 20"));
	CHECK_THAT(f.fails("trackLayout.set", {{"heights", {height(audio, std::numeric_limits<double>::infinity())}}}),
		ContainsSubstring("must be at most 400"));
	CHECK(f.layout() == Json{{"heights", Json::array()}, {"folded", Json::array()}});
}

// #1131: JSON has no NaN or Infinity, and the parser refuses a number that overflows, so a file never reaches the
// check for them in trackLayoutFromJson; a Json built in memory does.
TEST_CASE("trackLayoutFromJson leaves out heights that are not finite and brings the others into range", "[unit]")
{
	const double nan = std::numeric_limits<double>::quiet_NaN();
	const double infinity = std::numeric_limits<double>::infinity();
	const engine::TrackLayout layout = engine::trackLayoutFromJson(
		Json{{"heights", {height(1, nan), height(2, infinity), height(3, -infinity), height(4, 90.0), height(5, 1e9)}},
			{"folded", {uint64_t{7}, uint64_t{7}, uint64_t{3}}}});
	CHECK(layout.heights == std::map<uint64_t, double>{{4, 90.0}, {5, 400.0}});
	CHECK(layout.folded == std::vector<uint64_t>{3, 7});
}

// #1258: the fold states of removed folders stay for undo through a folded set, which replaces the folded folders
// among the tracks that are there.
TEST_CASE("a folded set keeps the fold states of removed folders for undo", "[unit]")
{
	Fixture f;
	std::mutex mutex;
	int changes = 0;
	const engine::Listener listener(f.engine,
		[&](const engine::Event& event)
		{
			const std::scoped_lock lock(mutex);
			if (event.name == "trackLayout.changed")
				++changes;
		});
	const uint64_t folder = f.track("folder");
	const uint64_t other = f.track("folder");
	f.call("trackLayout.set", {{"folded", {folder}}});
	f.call("track.remove", {{"track", folder}});
	const Json without = f.layout();
	REQUIRE(without.at("folded").empty());
	const auto revision = [&f] { return f.call("project.revision").at("revision").get<uint64_t>(); };
	const uint64_t before = revision();
	const int count = changes;

	// The folded list that trackLayout.get returns changes nothing and keeps the removed folder's fold state.
	CHECK(f.call("trackLayout.set", {{"folded", without.at("folded")}}) == without);
	CHECK(revision() == before);
	{
		const std::scoped_lock lock(mutex);
		CHECK(changes == count);
	}

	// Another folded set replaces the folded folders among the folders there, keeping the removed one's state.
	CHECK(f.call("trackLayout.set", {{"folded", {other}}}).at("folded") == Json{other});
	CHECK(revision() == before + 1);
	f.call("history.undo");
	CHECK(f.layout().at("folded") == Json{folder, other});
}

// #1258: a no-op set in a transaction doesn't decide the transaction, and a transaction of only a no-op set changes
// nothing.
TEST_CASE("a no-op settings set in a transaction leaves its undo step and revision to the other commands", "[unit]")
{
	Fixture f;
	const uint64_t audio = f.track("audio");
	f.call("trackLayout.set", {{"heights", {height(audio, 80.0)}}});
	const Json layout = f.layout();
	const Json set = {{"heights", layout.at("heights")}, {"folded", layout.at("folded")}};
	const auto revision = [&f] { return f.call("project.revision").at("revision").get<uint64_t>(); };
	const auto trackName = [&f, audio]
	{
		const Json project = f.call("project.get");
		for (const Json& track : project.at("tracks"))
			if (track.at("id") == audio)
				return track.at("name").get<std::string>();
		return std::string();
	};
	const std::string name = trackName();
	const uint64_t before = revision();
	const Json history = f.call("history.get");

	// The track command records its step and advances the revision; the no-op set doesn't take either away.
	f.call("history.transaction",
		{{"description", "Rename and set layout"},
			{"commands",
				{{{"command", "track.set"}, {"parameters", {{"track", audio}, {"name", "Renamed"}}}},
					{{"command", "trackLayout.set"}, {"parameters", set}}}}});
	CHECK(revision() == before + 1);
	CHECK(f.call("history.get").at("position").get<uint64_t>() == history.at("position").get<uint64_t>() + 1);
	CHECK(trackName() == "Renamed");
	CHECK(f.layout() == layout);
	f.call("history.undo");
	CHECK(trackName() == name);
	CHECK(f.layout() == layout);

	// A transaction of only a no-op set changes neither the revision nor the history, and announces nothing.
	std::mutex mutex;
	int changes = 0;
	const engine::Listener listener(f.engine,
		[&](const engine::Event& event)
		{
			const std::scoped_lock lock(mutex);
			if (event.name == "trackLayout.changed")
				++changes;
		});
	const uint64_t afterUndo = revision();
	const size_t steps = f.call("history.get").at("steps").size();
	const Json stepsBefore = f.call("history.get");
	f.call("history.transaction",
		{{"description", "Set layout"}, {"commands", {{{"command", "trackLayout.set"}, {"parameters", set}}}}});
	CHECK(revision() == afterUndo);
	CHECK(f.call("history.get").at("steps").size() == steps);
	CHECK(f.call("history.get").at("position") == stepsBefore.at("position"));
	{
		const std::scoped_lock lock(mutex);
		CHECK(changes == 0);
	}
}

// #1258: removing a track with a height or fold state changes what trackLayout.get returns, which is announced as
// undo and redo announce it.
TEST_CASE("track.remove announces the track layout when a removed track has a height or fold state", "[unit]")
{
	Fixture f;
	std::mutex mutex;
	std::vector<Json> changes;
	const engine::Listener listener(f.engine,
		[&](const engine::Event& event)
		{
			const std::scoped_lock lock(mutex);
			if (event.name == "trackLayout.changed")
				changes.push_back(event.data);
		});
	const auto announced = [&]
	{
		const std::scoped_lock lock(mutex);
		return changes;
	};
	const auto forget = [&]
	{
		const std::scoped_lock lock(mutex);
		changes.clear();
	};
	const uint64_t folder = f.track("folder");
	const uint64_t audio = f.track("audio");
	const uint64_t plain = f.track("audio");
	f.call("trackLayout.set", {{"heights", {height(audio, 80.0)}}, {"folded", {folder}}});
	forget();

	// A removed track with a height announces the layout without it.
	f.call("track.remove", {{"track", audio}});
	REQUIRE(announced().size() == 1);
	CHECK(announced()[0] == f.layout());

	// A removed track without a height or fold state changes nothing in the layout.
	forget();
	f.call("track.remove", {{"track", plain}});
	CHECK(announced().empty());

	// In a transaction the layout is announced once, with what it left.
	forget();
	f.call("history.transaction",
		{{"description", "Remove folder"},
			{"commands", {{{"command", "track.remove"}, {"parameters", {{"track", folder}}}}}}});
	REQUIRE(announced().size() == 1);
	CHECK(announced()[0] == Json{{"heights", Json::array()}, {"folded", Json::array()}});
}

TEST_CASE("lanes have heights of their own, kept like the tracks' (#3371)", "[unit]")
{
	Fixture f;
	const uint64_t midi = f.track("midi");
	const auto lane = [midi](int number, double dp) { return Json{{"track", midi}, {"lane", number}, {"height", dp}}; };
	const auto set = [&f](const Json& heights) { return f.call("trackLayout.set", {{"laneHeights", heights}}); };
	CHECK(!f.layout().contains("laneHeights"));
	const size_t steps = f.call("history.get").at("steps").size();
	CHECK(set(Json::array({lane(2, 60.0), lane(0, 30.0)})).at("laneHeights") == Json{lane(0, 30.0), lane(2, 60.0)});
	CHECK(set(Json::array({lane(2, 70.0)})).at("laneHeights") == Json{lane(0, 30.0), lane(2, 70.0)});
	CHECK(f.call("history.get").at("steps").size() == steps);
	CHECK(f.call("project.get").at("trackLayout") == f.layout());

	// A removed track's stay for undo.
	f.call("track.remove", {{"track", midi}});
	CHECK(!f.layout().contains("laneHeights"));
	f.call("history.undo");
	CHECK(f.layout().at("laneHeights") == Json{lane(0, 30.0), lane(2, 70.0)});

	CHECK_THAT(
		f.fails("trackLayout.set", {{"laneHeights", Json::array({lane(0, 19.0)})}}), ContainsSubstring("height"));
	CHECK_THAT(
		f.fails("trackLayout.set", {{"laneHeights", {{{"track", f.track("group")}, {"lane", 0}, {"height", 40.0}}}}}),
		ContainsSubstring("no lanes"));
	// A file's are checked as the tracks' are.
	const engine::TrackLayout read = engine::trackLayoutFromJson(
		{{"laneHeights", {lane(1, 1000.0), lane(-1, 50.0), lane(1001, 50.0), {{"track", midi}, {"lane", 0}}, 5}}});
	CHECK(read.laneHeights == std::map<engine::ObjectId, std::map<int, double>>{{midi, {{1, 400.0}}}});
}
