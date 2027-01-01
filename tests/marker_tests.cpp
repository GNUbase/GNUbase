// SPDX-License-Identifier: GPL-3.0-or-later
// Marker tracks, position and cycle markers, and locating with them (#91); marker CSV files (#171).
#include "engine/document/document.h"
#include "engine/document/rendersnapshot.h"
#include "engine/engine.h"
#include "engine/time/tempomap.h"
#include "testutils/testutils.h"

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <string>
#include <tuple>
#include <utility>
#include <variant>
#include <vector>

using namespace gnubase::engine;
using Catch::Matchers::ContainsSubstring;
using gnubase::time::g_maxPosition;
using gnubase::time::g_ticksPerQuarter;

namespace
{
	// At the default 120 BPM and 48 kHz, a quarter note lasts 24000 samples.
	constexpr int64_t g_quarterSamples = 24000;

	Json run(Client& client, const std::string& command, Json parameters = Json::object())
	{
		const Result result = client.call(command, std::move(parameters));
		INFO(command << " failed: " << result.error);
		REQUIRE(result.ok());
		return result.value;
	}

	std::string reject(Client& client, const std::string& command, Json parameters = Json::object())
	{
		const Result result = client.call(command, std::move(parameters));
		INFO(command << " succeeded: " << result.value.dump());
		REQUIRE(!result.ok());
		return result.error;
	}

	ObjectId idOf(const Json& object)
	{
		return object.at("id").get<ObjectId>();
	}

	ObjectId addMarkerTrack(Client& client, Json parameters = Json::object())
	{
		parameters["type"] = "marker";
		return idOf(run(client, "track.add", std::move(parameters)).at("track"));
	}

	// Adds a marker and returns it.
	Json addMarker(Client& client, Json parameters)
	{
		return run(client, "marker.add", std::move(parameters)).at("marker");
	}

	Json addPosition(Client& client, int64_t quarters, const std::string& name = "")
	{
		return addMarker(client, {{"position", quarters * g_ticksPerQuarter}, {"name", name}});
	}

	Json addCycle(Client& client, int64_t from, int64_t to, const std::string& name = "")
	{
		return addMarker(client,
			{{"type", "cycle"}, {"position", from * g_ticksPerQuarter}, {"end", to * g_ticksPerQuarter},
				{"name", name}});
	}

	int64_t cursor(Client& client)
	{
		return run(client, "transport.get").at("position").get<int64_t>();
	}

	std::vector<std::string> eventNames(Client& client)
	{
		std::vector<std::string> names;
		while (const auto message = client.poll())
			if (const auto* event = std::get_if<Event>(&*message))
				names.push_back(event->name);
		return names;
	}

	std::vector<std::string> markerNames(Client& client, Json parameters = Json::object())
	{
		std::vector<std::string> names;
		const Json list = run(client, "marker.list", std::move(parameters));
		for (const Json& marker : list.at("markers"))
			names.push_back(marker.at("name").get<std::string>());
		return names;
	}

	// The cycle markers on a track as number, start and end in quarters, name and color.
	using Cycle = std::tuple<int, int64_t, int64_t, std::string, std::string>;
	std::vector<Cycle> cycleMarkers(Client& client, ObjectId track)
	{
		std::vector<Cycle> found;
		const Json list = run(client, "marker.list", {{"track", track}});
		for (const Json& marker : list.at("markers"))
			if (marker.at("type") == "cycle")
				found.emplace_back(marker.at("number").get<int>(),
					marker.at("positionSamples").get<int64_t>() / g_quarterSamples,
					marker.at("endSamples").get<int64_t>() / g_quarterSamples, marker.at("name").get<std::string>(),
					marker.at("color").is_string() ? marker.at("color").get<std::string>() : std::string());
		return found;
	}
}

TEST_CASE("marker tracks are named, limited to ten and the newest one is active", "[unit]")
{
	Engine engine;
	Client client(engine);
	const Json first = run(client, "track.add", {{"type", "marker"}});
	CHECK(first.at("track").at("name") == "Markers");
	CHECK(first.at("track").at("channel") == 0);
	CHECK(first.at("channel").is_null()); // marker tracks have no mixer channel
	const ObjectId second = addMarkerTrack(client);
	CHECK(run(client, "project.get").at("tracks").at(1).at("name") == "Marker 01");
	CHECK(run(client, "project.get").at("activeMarkerTrack") == second);
	CHECK(engine.renderSnapshots().acquire().channels.empty());

	for (int i = 2; i < 10; ++i)
		addMarkerTrack(client);
	CHECK_THAT(reject(client, "track.add", {{"type", "marker"}}), ContainsSubstring("10 marker tracks"));

	const ObjectId folder = idOf(run(client, "track.add", {{"type", "folder"}}).at("track"));
	CHECK_THAT(reject(client, "track.move", {{"track", second}, {"parent", folder}, {"index", 0}}),
		ContainsSubstring("folder"));
	run(client, "project.new");
	const ObjectId folder2 = idOf(run(client, "track.add", {{"type", "folder"}}).at("track"));
	CHECK_THAT(reject(client, "track.add", {{"type", "marker"}, {"parent", folder2}}), ContainsSubstring("folder"));
	CHECK_THAT(reject(client, "track.add", {{"type", "marker"}, {"channels", 2}}), ContainsSubstring("channels"));
}

TEST_CASE("activating marker tracks, and removing the active one activates the topmost", "[unit]")
{
	Engine engine;
	Client client(engine);
	Client listener(engine);
	const ObjectId first = addMarkerTrack(client);
	const ObjectId second = addMarkerTrack(client);
	const ObjectId third = addMarkerTrack(client);
	CHECK(run(client, "project.get").at("activeMarkerTrack") == third);

	eventNames(listener);
	run(client, "marker.activateTrack", {{"track", second}});
	CHECK(run(client, "project.get").at("activeMarkerTrack") == second);
	CHECK(eventNames(listener) == std::vector<std::string>{"marker.trackActivated", "history.changed"});
	const ObjectId audio = idOf(run(client, "track.add", {{"type", "audio"}}).at("track"));
	CHECK_THAT(reject(client, "marker.activateTrack", {{"track", audio}}), ContainsSubstring("not a marker track"));

	run(client, "track.move", {{"track", third}, {"parent", 0}, {"index", 0}}); // third is now the topmost
	addPosition(client, 1);
	run(client, "track.remove", {{"track", second}});
	const Json project = run(client, "project.get");
	CHECK(project.at("activeMarkerTrack") == third);
	CHECK(project.at("markers").empty()); // the removed track's markers go with it
	run(client, "track.remove", {{"track", third}});
	CHECK(run(client, "project.get").at("activeMarkerTrack") == first);
	run(client, "track.remove", {{"track", first}});
	CHECK(run(client, "project.get").at("activeMarkerTrack") == 0);
}

TEST_CASE("position and cycle markers get their own id numbers per track", "[unit]")
{
	Engine engine;
	Client client(engine);
	Client listener(engine);
	const ObjectId track = addMarkerTrack(client);
	eventNames(listener);

	const Json intro = addPosition(client, 0, "Intro");
	CHECK(intro.at("track") == track);
	CHECK(intro.at("type") == "position");
	CHECK(intro.at("number") == 1);
	CHECK(intro.at("position") == 0);
	CHECK(intro.at("end").is_null());
	CHECK(intro.at("name") == "Intro");
	CHECK(intro.at("color").is_null());
	CHECK(eventNames(listener) == std::vector<std::string>{"marker.added", "history.changed"});

	const Json verse = addCycle(client, 4, 12, "Verse");
	CHECK(verse.at("type") == "cycle");
	CHECK(verse.at("number") == 1); // cycle markers count separately
	CHECK(verse.at("end") == 12 * g_ticksPerQuarter);
	CHECK(addPosition(client, 8).at("number") == 2);

	// The first free number goes to the next marker; a number can be given if it is free.
	run(client, "marker.remove", {{"markers", {idOf(intro)}}});
	CHECK(addPosition(client, 16).at("number") == 1);
	CHECK(addMarker(client, {{"position", 20 * g_ticksPerQuarter}, {"number", 7}}).at("number") == 7);
	CHECK_THAT(reject(client, "marker.add", {{"position", 0}, {"number", 7}}), ContainsSubstring("7"));
	CHECK_THAT(reject(client, "marker.add", {{"position", 0}, {"number", 0}}), ContainsSubstring("number"));

	// Numbering again follows the order on the track.
	run(client, "marker.renumber", {{"type", "position"}});
	std::vector<int64_t> numbers;
	const Json list = run(client, "marker.list");
	for (const Json& marker : list.at("markers"))
		if (marker.at("type") == "position")
			numbers.push_back(marker.at("number").get<int64_t>());
	CHECK(numbers == std::vector<int64_t>{1, 2, 3});
}

TEST_CASE("adding a marker without a marker track adds one", "[unit]")
{
	Engine engine;
	Client client(engine);
	Client listener(engine);
	eventNames(listener);
	const Json marker = addPosition(client, 2, "Drop");
	const Json project = run(client, "project.get");
	REQUIRE(project.at("tracks").size() == 1);
	CHECK(project.at("tracks").at(0).at("type") == "marker");
	CHECK(project.at("activeMarkerTrack") == marker.at("track"));
	const std::vector<std::string> names = eventNames(listener);
	CHECK(names ==
		std::vector<std::string>{
			"track.added", "marker.trackActivated", "marker.added", "history.changed", "project.titleChanged"});

	run(client, "history.undo"); // one step
	CHECK(run(client, "project.get").at("tracks").empty());
	CHECK(run(client, "project.get").at("activeMarkerTrack") == 0);
}

TEST_CASE("markers default to the cursor and the locators", "[unit]")
{
	Engine engine;
	Client client(engine);
	run(client, "transport.locate", {{"position", 2 * g_quarterSamples}});
	run(client, "transport.set", {{"left", 4 * g_quarterSamples}, {"right", 8 * g_quarterSamples}});

	CHECK(addMarker(client, Json::object()).at("position") == 2 * g_ticksPerQuarter);
	const Json cycle = addMarker(client, {{"type", "cycle"}});
	CHECK(cycle.at("position") == 4 * g_ticksPerQuarter);
	CHECK(cycle.at("end") == 8 * g_ticksPerQuarter);
	CHECK_THAT(reject(client, "marker.add", {{"type", "cycle"}, {"position", 0}}), ContainsSubstring("end"));
	CHECK_THAT(
		reject(client, "marker.add", {{"type", "cycle"}, {"position", 100}, {"end", 100}}), ContainsSubstring("end"));
	CHECK_THAT(reject(client, "marker.add", {{"position", 0}, {"end", 100}}), ContainsSubstring("end"));
	CHECK_THAT(reject(client, "marker.add", {{"position", -1}}), ContainsSubstring("negative"));
	run(client, "transport.set", {{"left", 8 * g_quarterSamples}, {"right", 4 * g_quarterSamples}});
	CHECK_THAT(reject(client, "marker.add", {{"type", "cycle"}}), ContainsSubstring("locators"));

	// On a linear marker track positions are in samples.
	const ObjectId linear = addMarkerTrack(client, {{"timeBase", "linear"}});
	CHECK(addMarker(client, {{"track", linear}}).at("position") == 2 * g_quarterSamples);
}

TEST_CASE("markers move, get renamed and move to other marker tracks", "[unit]")
{
	Engine engine;
	Client client(engine);
	Client listener(engine);
	const ObjectId first = addMarkerTrack(client);
	const Json marker = addPosition(client, 1, "Intro");
	const Json cycle = addCycle(client, 4, 8, "Verse");
	eventNames(listener);

	Json changed =
		run(client, "marker.set", {{"marker", idOf(marker)}, {"name", "Start"}, {"color", "#ff0000"}}).at("marker");
	CHECK(changed.at("name") == "Start");
	CHECK(changed.at("color") == "#ff0000");
	CHECK(eventNames(listener) == std::vector<std::string>{"marker.changed", "history.changed"});

	// Moving a cycle marker's start moves all of it unless the end is given.
	changed = run(client, "marker.set", {{"marker", idOf(cycle)}, {"position", 6 * g_ticksPerQuarter}}).at("marker");
	CHECK(changed.at("position") == 6 * g_ticksPerQuarter);
	CHECK(changed.at("end") == 10 * g_ticksPerQuarter);
	changed = run(client, "marker.set", {{"marker", idOf(cycle)}, {"end", 7 * g_ticksPerQuarter}}).at("marker");
	CHECK(changed.at("end") == 7 * g_ticksPerQuarter);
	CHECK_THAT(reject(client, "marker.set", {{"marker", idOf(cycle)}, {"end", 6 * g_ticksPerQuarter}}),
		ContainsSubstring("end"));
	CHECK_THAT(reject(client, "marker.set", {{"marker", idOf(marker)}, {"end", 0}}), ContainsSubstring("end"));

	// To the cursor.
	run(client, "transport.locate", {{"position", 3 * g_quarterSamples}});
	changed = run(client, "marker.set", {{"marker", idOf(cycle)}, {"position", "cursor"}}).at("marker");
	CHECK(changed.at("position") == 3 * g_ticksPerQuarter);
	CHECK(changed.at("end") == 4 * g_ticksPerQuarter);

	// Numbers stay unique on a track.
	const Json other = addPosition(client, 2);
	CHECK_THAT(reject(client, "marker.set", {{"marker", idOf(other)}, {"number", 1}}), ContainsSubstring("1"));
	CHECK(run(client, "marker.set", {{"marker", idOf(other)}, {"number", 5}}).at("marker").at("number") == 5);

	// On another track a marker takes the first free number there, in that track's time base.
	const ObjectId second = addMarkerTrack(client, {{"timeBase", "linear"}});
	addMarker(client, {{"track", second}, {"position", 0}});
	changed = run(client, "marker.set", {{"marker", idOf(marker)}, {"track", second}}).at("marker");
	CHECK(changed.at("track") == second);
	CHECK(changed.at("number") == 2);
	CHECK(changed.at("position") == g_quarterSamples);
	const ObjectId audio = idOf(run(client, "track.add", {{"type", "audio"}}).at("track"));
	CHECK_THAT(reject(client, "marker.set", {{"marker", idOf(marker)}, {"track", audio}}),
		ContainsSubstring("not a marker track"));
	CHECK(markerNames(client, {{"track", first}}) == std::vector<std::string>{"", "Verse"});

	run(client, "marker.remove", {{"markers", {idOf(marker), idOf(cycle)}}});
	CHECK(run(client, "marker.list", {{"track", second}}).at("markers").size() == 1);
	CHECK_THAT(reject(client, "marker.remove", {{"markers", {idOf(other), 999}}}), ContainsSubstring("999"));
	CHECK(run(client, "marker.list", {{"track", first}}).at("markers").size() == 1); // nothing was removed
}

TEST_CASE("a marker track's time base and the sample rate keep markers at their time", "[unit]")
{
	Engine engine;
	Client client(engine);
	const ObjectId track = addMarkerTrack(client);
	const Json cycle = addCycle(client, 2, 4);
	run(client, "track.set", {{"track", track}, {"timeBase", "linear"}});
	Json marker = run(client, "marker.list").at("markers").at(0);
	CHECK(marker.at("position") == 2 * g_quarterSamples);
	CHECK(marker.at("end") == 4 * g_quarterSamples);
	run(client, "project.set", {{"sampleRate", 96000.0}});
	marker = run(client, "marker.list").at("markers").at(0);
	CHECK(marker.at("position") == 4 * g_quarterSamples);
	CHECK(marker.at("positionSamples") == 4 * g_quarterSamples);
	CHECK(marker.at("endSamples") == 8 * g_quarterSamples);
	CHECK(idOf(marker) == idOf(cycle));
}

TEST_CASE("markers end at the longest project, on linear and musical marker tracks", "[unit]")
{
	// Past it, marker.locate and marker.setLocators would send positions that the transport refuses (#686).
	Engine engine;
	Client client(engine);
	const ObjectId linear = addMarkerTrack(client, {{"timeBase", "linear"}});
	const ObjectId musical = addMarkerTrack(client, {{"timeBase", "musical"}});
	for (const auto& [track, longest] :
		{std::pair{linear, g_maxPosition}, std::pair{musical, longestProjectTicks(newProject())}})
	{
		INFO("longest " << longest);
		const std::string past = "must be at most " + std::to_string(longest) + ", the longest project";
		CHECK_THAT(reject(client, "marker.add", {{"track", track}, {"position", longest + 1}}),
			ContainsSubstring("position " + past));
		CHECK_THAT(
			reject(client, "marker.add", {{"track", track}, {"type", "cycle"}, {"position", 0}, {"end", longest + 1}}),
			ContainsSubstring("end " + past));
		const Json marker = addMarker(client, {{"track", track}, {"position", longest}});
		CHECK(marker.at("position") == longest);
		CHECK_THAT(reject(client, "marker.set", {{"marker", idOf(marker)}, {"position", longest + 1}}),
			ContainsSubstring("position " + past));

		// A cycle marker moves as a whole, so not when that takes its end past it.
		const ObjectId cycle =
			idOf(addMarker(client, {{"track", track}, {"type", "cycle"}, {"position", 0}, {"end", longest}}));
		CHECK_THAT(reject(client, "marker.set", {{"marker", cycle}, {"position", 1}}),
			ContainsSubstring("the marker's end would lie past the end of the longest project"));
		CHECK_THAT(
			reject(client, "marker.set", {{"marker", cycle}, {"end", longest + 1}}), ContainsSubstring("end " + past));
		const Json moved =
			run(client, "marker.set", {{"marker", cycle}, {"position", 1}, {"end", longest}}).at("marker");
		CHECK(moved.at("position") == 1);
		CHECK(moved.at("end") == longest);
	}
}

TEST_CASE("cycle markers end at least one sample after their position and stay so when rebased or rescaled", "[unit]")
{
	Engine engine;
	Client client(engine);
	const ObjectId musical = addMarkerTrack(client);
	// At 120 BPM and 48 kHz a sample is about 72 ticks.
	CHECK_THAT(reject(client, "marker.add", {{"type", "cycle"}, {"position", 0}, {"end", 1}}),
		ContainsSubstring("one sample"));
	const Json shortest = addMarker(client, {{"type", "cycle"}, {"position", 0}, {"end", 80}});
	CHECK_THAT(
		reject(client, "marker.set", {{"marker", idOf(shortest)}, {"end", 30}}), ContainsSubstring("one sample"));
	const ObjectId linear = addMarkerTrack(client, {{"timeBase", "linear"}});
	CHECK_THAT(reject(client, "marker.add", {{"type", "cycle"}, {"position", 5}, {"end", 5}}),
		ContainsSubstring("one sample"));
	const Json sample = addMarker(client, {{"type", "cycle"}, {"position", 5}, {"end", 6}});

	// Rebasing keeps a one-sample cycle marker one sample long.
	run(client, "track.set", {{"track", linear}, {"timeBase", "musical"}});
	run(client, "track.set", {{"track", linear}, {"timeBase", "linear"}});
	Json marker = run(client, "marker.list", {{"track", linear}}).at("markers").at(0);
	CHECK(marker.at("position") == 5);
	CHECK(marker.at("end") == 6);
	run(client, "track.set", {{"track", musical}, {"timeBase", "linear"}});
	marker = run(client, "marker.list", {{"track", musical}}).at("markers").at(0);
	CHECK(marker.at("position") == 0);
	CHECK(marker.at("end") == 1);
	run(client, "track.set", {{"track", musical}, {"timeBase", "musical"}});

	// A lower sample rate would make both shorter than a sample: their ends move to one sample after the position.
	run(client, "project.set", {{"sampleRate", 16000.0}});
	for (const ObjectId track : {musical, linear})
	{
		marker = run(client, "marker.list", {{"track", track}}).at("markers").at(0);
		INFO(marker.dump());
		CHECK(marker.at("endSamples").get<int64_t>() == marker.at("positionSamples").get<int64_t>() + 1);
	}
	CHECK(run(client, "marker.list", {{"track", linear}}).at("markers").at(0).at("position") == 2);
	CHECK(run(client, "marker.list", {{"track", linear}}).at("markers").at(0).at("end") == 3);
	// It still renames, and makes a range for the locators.
	run(client, "marker.set", {{"marker", idOf(shortest)}, {"name", "Short"}});
	const Json locators = run(client, "marker.setLocators", {{"marker", idOf(sample)}});
	CHECK(locators.at("right").get<int64_t>() == locators.at("left").get<int64_t>() + 1);
}

TEST_CASE("marker.list lists a track's markers in timeline order with their samples", "[unit]")
{
	Engine engine;
	Client client(engine);
	CHECK(run(client, "marker.list") == Json{{"track", 0}, {"markers", Json::array()}});
	const ObjectId first = addMarkerTrack(client);
	addPosition(client, 8, "C");
	addCycle(client, 0, 4, "A");
	addPosition(client, 2, "B");
	const ObjectId second = addMarkerTrack(client);
	addPosition(client, 1, "Other");

	CHECK(markerNames(client) == std::vector<std::string>{"Other"}); // the active track
	const Json list = run(client, "marker.list", {{"track", first}});
	CHECK(list.at("track") == first);
	CHECK(markerNames(client, {{"track", first}}) == std::vector<std::string>{"A", "B", "C"});
	CHECK(list.at("markers").at(0).at("positionSamples") == 0);
	CHECK(list.at("markers").at(0).at("endSamples") == 4 * g_quarterSamples);
	CHECK(list.at("markers").at(1).at("endSamples").is_null());
	CHECK_THAT(reject(client, "marker.list", {{"track", second + 100}}), ContainsSubstring("no track"));
}

TEST_CASE("project.get gives each marker its position and end in project samples", "[unit]")
{
	Engine engine;
	Client client(engine);
	addMarkerTrack(client);
	run(client, "project.set", {{"tempoTrackActive", true}});
	run(client, "tempo.add", {{"position", g_ticksPerQuarter}, {"bpm", 60.0}, {"ramp", false}});
	const Json position = addPosition(client, 6, "Position");
	const Json cycle = addCycle(client, 6, 8, "Cycle");
	const Json markers = run(client, "project.get").at("markers");
	REQUIRE(markers.size() == 2);
	for (const Json& marker : markers)
	{
		// 6 quarters: the first at 120 BPM (0.5 s), the other five at 60 BPM (5 s): 264000 samples; 8 quarters: 360000.
		if (idOf(marker) == idOf(position))
		{
			CHECK(marker.at("positionSamples") == 264000);
			CHECK(marker.at("endSamples").is_null());
		}
		else
		{
			CHECK(idOf(marker) == idOf(cycle));
			CHECK(marker.at("positionSamples") == 264000);
			CHECK(marker.at("endSamples") == 360000);
		}
	}
}

TEST_CASE("locating to the next and previous marker and to marker N", "[unit]")
{
	Engine engine;
	Client client(engine);
	Client listener(engine);
	addMarkerTrack(client);
	const Json one = addPosition(client, 2, "One");
	const Json verse = addCycle(client, 4, 8, "Verse");
	const Json two = addPosition(client, 10, "Two");
	eventNames(listener);

	// Position markers and the start and end of cycle markers, from the cursor on.
	Json result = run(client, "marker.locateNext");
	CHECK(result.at("position") == 2 * g_quarterSamples);
	CHECK(result.at("marker").at("id") == idOf(one));
	CHECK(cursor(client) == 2 * g_quarterSamples);
	CHECK(eventNames(listener) == std::vector<std::string>{"transport.changed"});
	CHECK(run(client, "marker.locateNext").at("marker").at("id") == idOf(verse));
	CHECK(run(client, "marker.locateNext").at("position") == 8 * g_quarterSamples);
	CHECK(run(client, "marker.locateNext").at("marker").at("id") == idOf(two));
	result = run(client, "marker.locateNext"); // nothing after the last one: the cursor stays
	CHECK(result.at("marker").is_null());
	CHECK(result.at("position") == 10 * g_quarterSamples);
	CHECK(eventNames(listener).size() == 3); // only the commands that located announced transport.changed

	CHECK(run(client, "marker.locatePrevious").at("position") == 8 * g_quarterSamples);
	CHECK(run(client, "marker.locatePrevious").at("position") == 4 * g_quarterSamples);
	run(client, "transport.locate", {{"position", (2 * g_quarterSamples) + 1}});
	CHECK(run(client, "marker.locatePrevious").at("position") == 2 * g_quarterSamples);
	CHECK(run(client, "marker.locatePrevious").at("marker").is_null());

	// By id number: position markers, or cycle markers by their start.
	CHECK(run(client, "marker.locate", {{"number", 2}}).at("position") == 10 * g_quarterSamples);
	CHECK(run(client, "marker.locate", {{"number", 1}, {"type", "cycle"}}).at("position") == 4 * g_quarterSamples);
	CHECK(run(client, "marker.locate", {{"marker", idOf(one)}}).at("position") == 2 * g_quarterSamples);
	CHECK(cursor(client) == 2 * g_quarterSamples);
	CHECK_THAT(reject(client, "marker.locate", {{"number", 9}}), ContainsSubstring("9"));
	CHECK_THAT(reject(client, "marker.locate"), ContainsSubstring("marker or number"));
	CHECK(cursor(client) == 2 * g_quarterSamples);

	// Other marker tracks don't count; locating changes no undo step.
	const ObjectId other = addMarkerTrack(client);
	CHECK(run(client, "marker.locateNext").at("marker").is_null());
	const auto steps = run(client, "history.get").at("steps").size();
	CHECK(run(client, "marker.locateNext", {{"track", other}}).at("marker").is_null());
	CHECK(run(client, "marker.locateNext", {{"track", one.at("track")}}).at("position") == 4 * g_quarterSamples);
	CHECK(run(client, "history.get").at("steps").size() == steps);
}

TEST_CASE("with transport.cycleFollowsMarkers, locating to a marker sets the locators to it", "[unit]")
{
	Engine engine;
	Client client(engine);
	addMarkerTrack(client);
	const Json one = addPosition(client, 2, "One");
	const Json verse = addCycle(client, 4, 8, "Verse");
	addPosition(client, 10, "Two");
	run(client, "transport.set", {{"left", 1}, {"right", 2}});
	const auto locators = [&client]
	{
		const Json transport = run(client, "transport.get");
		return std::make_pair(transport.at("left").get<int64_t>(), transport.at("right").get<int64_t>());
	};

	// Off by default: the locators stay.
	run(client, "marker.locate", {{"number", 1}, {"type", "cycle"}});
	CHECK(locators() == std::make_pair<int64_t, int64_t>(1, 2));

	// A cycle marker's range; a position marker up to the next marker after it on its track.
	run(client, "settings.set", {{"key", "transport.cycleFollowsMarkers"}, {"value", true}});
	run(client, "marker.locate", {{"marker", idOf(verse)}});
	CHECK(locators() == std::make_pair(4 * g_quarterSamples, 8 * g_quarterSamples));
	run(client, "marker.locate", {{"marker", idOf(one)}});
	CHECK(locators() == std::make_pair(2 * g_quarterSamples, 4 * g_quarterSamples));
	CHECK(cursor(client) == 2 * g_quarterSamples);

	// Locating to the next and previous marker too; the last marker has nothing after it, the locators stay.
	run(client, "marker.locateNext");
	CHECK(locators() == std::make_pair(4 * g_quarterSamples, 8 * g_quarterSamples));
	run(client, "marker.locateNext"); // the cycle marker's end
	CHECK(locators() == std::make_pair(4 * g_quarterSamples, 8 * g_quarterSamples));
	run(client, "marker.locateNext");
	CHECK(cursor(client) == 10 * g_quarterSamples);
	CHECK(locators() == std::make_pair(4 * g_quarterSamples, 8 * g_quarterSamples));
	run(client, "marker.locatePrevious");
	run(client, "marker.locatePrevious");
	run(client, "marker.locatePrevious");
	CHECK(cursor(client) == 2 * g_quarterSamples);
	CHECK(locators() == std::make_pair(2 * g_quarterSamples, 4 * g_quarterSamples));

	// Off again, they stay.
	run(client, "settings.set", {{"key", "transport.cycleFollowsMarkers"}, {"value", false}});
	run(client, "marker.locate", {{"marker", idOf(verse)}});
	CHECK(locators() == std::make_pair(2 * g_quarterSamples, 4 * g_quarterSamples));
}

TEST_CASE("marker commands see a locate that the running audio device has not applied yet", "[integration]")
{
	Engine engine;
	Client client(engine);
	run(client, "audio.setDevice", {{"blockSize", 8192}}); // a block every 170 ms: a locate waits for the next one
	run(client, "audio.start");
	addMarkerTrack(client);
	const Json one = addPosition(client, 2, "One");
	const Json two = addPosition(client, 4, "Two");

	CHECK(run(client, "marker.locateNext").at("marker").at("id") == idOf(one));
	CHECK(run(client, "marker.locateNext").at("marker").at("id") == idOf(two));
	CHECK(run(client, "marker.locatePrevious").at("marker").at("id") == idOf(one));
	CHECK(cursor(client) == 2 * g_quarterSamples);

	run(client, "transport.locate", {{"position", 3 * g_quarterSamples}});
	CHECK(addMarker(client, {{"name", "Here"}}).at("position") == 3 * g_ticksPerQuarter);
	run(client, "transport.locate", {{"position", 5 * g_quarterSamples}});
	CHECK(
		addMarker(client, {{"type", "cycle"}, {"position", 0}, {"end", "cursor"}}).at("end") == 5 * g_ticksPerQuarter);
	run(client, "transport.locate", {{"position", 6 * g_quarterSamples}});
	CHECK(run(client, "marker.set", {{"marker", idOf(one)}, {"position", "cursor"}}).at("marker").at("position") ==
		6 * g_ticksPerQuarter);
	run(client, "audio.stop");
}

TEST_CASE("markers on musical and linear marker tracks locate to their samples", "[unit]")
{
	Engine engine;
	Client client(engine);
	addMarkerTrack(client);
	addPosition(client, 4);
	const ObjectId linear = addMarkerTrack(client, {{"timeBase", "linear"}});
	addMarker(client, {{"track", linear}, {"position", 12345}});
	CHECK(run(client, "marker.locate", {{"number", 1}}).at("position") == 12345);
	run(client, "marker.activateTrack", {{"track", run(client, "project.get").at("tracks").at(0).at("id")}});
	CHECK(run(client, "marker.locate", {{"number", 1}}).at("position") == 4 * g_quarterSamples);
}

TEST_CASE("cycle markers set the locators, and markers bound range selections", "[unit]")
{
	Engine engine;
	Client client(engine);
	addMarkerTrack(client);
	const Json verse = addCycle(client, 4, 8, "Verse");
	const Json chorus = addCycle(client, 8, 16, "Chorus");
	const Json drop = addPosition(client, 20, "Drop");

	Json result = run(client, "marker.setLocators", {{"number", 2}});
	CHECK(result.at("left") == 8 * g_quarterSamples);
	CHECK(result.at("right") == 16 * g_quarterSamples);
	CHECK(result.at("marker").at("id") == idOf(chorus));
	const Json transport = run(client, "transport.get");
	CHECK(transport.at("left") == 8 * g_quarterSamples);
	CHECK(transport.at("right") == 16 * g_quarterSamples);
	result = run(client, "marker.setLocators", {{"marker", idOf(verse)}});
	CHECK(result.at("left") == 4 * g_quarterSamples);
	CHECK_THAT(reject(client, "marker.setLocators", {{"marker", idOf(drop)}}), ContainsSubstring("cycle marker"));
	CHECK_THAT(reject(client, "marker.setLocators", {{"number", 3}}), ContainsSubstring("3"));

	// The range between the markers around a position: what a range selection between markers spans.
	result = run(client, "marker.range", {{"position", 17 * g_quarterSamples}});
	CHECK(result.at("start") == 16 * g_quarterSamples);
	CHECK(result.at("end") == 20 * g_quarterSamples);
	result = run(client, "marker.range", {{"position", 4 * g_quarterSamples}});
	CHECK(result.at("start") == 4 * g_quarterSamples);
	CHECK(result.at("end") == 8 * g_quarterSamples);
	CHECK_THAT(reject(client, "marker.range", {{"position", g_quarterSamples}}), ContainsSubstring("before"));
	CHECK_THAT(reject(client, "marker.range", {{"position", 21 * g_quarterSamples}}), ContainsSubstring("after"));
}

TEST_CASE("range.cut and range.delete take the range out of the markers as out of events", "[unit]")
{
	Engine engine;
	Client client(engine);
	// On marker track 1 the cycle marker Verse from quarter 4 to 12, red, and the position markers Drop at 6 and Late
	// at 8; on marker track 2 a cycle marker from 4 to 12 too.
	const ObjectId first = addMarkerTrack(client);
	const ObjectId verse = idOf(addCycle(client, 4, 12, "Verse"));
	run(client, "marker.set", {{"marker", verse}, {"color", "#ff0000"}});
	addPosition(client, 6, "Drop");
	addPosition(client, 8, "Late");
	const ObjectId second = addMarkerTrack(client);
	addCycle(client, 4, 12, "Other");
	const auto range = [first](int64_t from, int64_t to, bool time = false)
	{
		return Json{
			{"start", from * g_quarterSamples}, {"end", to * g_quarterSamples}, {"tracks", {first}}, {"time", time}};
	};
	const std::vector<Cycle> whole = {{1, 4, 12, "Verse", "#ff0000"}};
	const std::vector<Cycle> split = {{2, 4, 6, "Verse", "#ff0000"}, {1, 8, 12, "Verse", "#ff0000"}};
	const std::vector<Cycle> other = {{1, 4, 12, "Other", ""}};
	REQUIRE(cycleMarkers(client, first) == whole);

	// A range inside it splits it in two, in one undo step (reference manual p. 425): the piece after the range is
	// the marker itself and keeps its number, the piece before it gets the first free number, with the same name and
	// color. The position markers in the range go; one at its end stays, as an event starting there does. The
	// markers of tracks outside the range stay.
	const size_t steps = run(client, "history.get").at("steps").size();
	run(client, "range.delete", range(6, 8));
	CHECK(cycleMarkers(client, first) == split);
	CHECK(markerNames(client, {{"track", first}}) == std::vector<std::string>{"Verse", "Late", "Verse"});
	const Json listed = run(client, "marker.list", {{"track", first}}).at("markers");
	const auto kept =
		std::find_if(listed.begin(), listed.end(), [verse](const Json& marker) { return idOf(marker) == verse; });
	REQUIRE(kept != listed.end());
	CHECK(kept->at("positionSamples") == 8 * g_quarterSamples);
	CHECK(cycleMarkers(client, second) == other);
	CHECK(run(client, "history.get").at("steps").size() == steps + 1);
	run(client, "history.undo");
	CHECK(cycleMarkers(client, first) == whole);
	CHECK(markerNames(client, {{"track", first}}) == std::vector<std::string>{"Verse", "Drop", "Late"});
	run(client, "history.redo");
	CHECK(cycleMarkers(client, first) == split);
	run(client, "history.undo");

	// One that the range crosses an end of, or starts or ends with, gets shorter; range.cut cuts as range.delete
	// deletes.
	for (const auto& [from, to, left] : std::vector<std::tuple<int64_t, int64_t, Cycle>>{
			 {4, 6, {1, 6, 12, "Verse", "#ff0000"}}, {2, 6, {1, 6, 12, "Verse", "#ff0000"}},
			 {10, 12, {1, 4, 10, "Verse", "#ff0000"}}, {10, 14, {1, 4, 10, "Verse", "#ff0000"}}})
	{
		run(client, "range.cut", range(from, to));
		CHECK(cycleMarkers(client, first) == std::vector<Cycle>{left});
		run(client, "history.undo");
	}

	// One that the range covers whole, as a double click in it selects it, or reaches past both of its ends, goes,
	// and the position markers in it too.
	for (const auto& [from, to] : std::vector<std::pair<int64_t, int64_t>>{{4, 12}, {2, 14}})
	{
		run(client, "range.cut", range(from, to));
		CHECK(markerNames(client, {{"track", first}}).empty());
		run(client, "history.undo");
	}

	// The markers in the range go before the ones across it are split, so the piece before the range gets the number
	// of a cycle marker in it, whichever was added first.
	run(client, "marker.add",
		{{"track", first}, {"type", "cycle"}, {"position", 6 * g_ticksPerQuarter}, {"end", 7 * g_ticksPerQuarter}});
	run(client, "range.cut", range(5, 8));
	CHECK(cycleMarkers(client, first) ==
		std::vector<Cycle>{{2, 4, 5, "Verse", "#ff0000"}, {1, 8, 12, "Verse", "#ff0000"}});
	run(client, "history.undo");
	run(client, "history.undo");
	REQUIRE(cycleMarkers(client, first) == whole);

	// Delete Time and Cut Time leave the markers where they are.
	run(client, "range.cut", range(6, 8, true));
	CHECK(cycleMarkers(client, first) == whole);
	CHECK(markerNames(client, {{"track", first}}).size() == 3);

	// Without tracks the range is on every track.
	run(client, "range.delete", {{"start", 6 * g_quarterSamples}, {"end", 8 * g_quarterSamples}});
	CHECK(cycleMarkers(client, first) == split);
	CHECK(cycleMarkers(client, second) == std::vector<Cycle>{{2, 4, 6, "Other", ""}, {1, 8, 12, "Other", ""}});
}

TEST_CASE("a range cuts every cycle marker on a track that it lies in, also on a linear marker track", "[unit]")
{
	Engine engine;
	Client client(engine);
	const auto byNumber = [&client](ObjectId track)
	{
		std::vector<Cycle> found = cycleMarkers(client, track);
		std::sort(found.begin(), found.end());
		return found;
	};

	// The cycle markers Verse from quarter 4 to 12 and Song from 2 to 14 on one track, numbered 1 and 2: a range from
	// 6 to 8 lies in both and splits both, and the pieces before it get the first free numbers one after the other.
	const ObjectId musical = addMarkerTrack(client);
	addCycle(client, 4, 12, "Verse");
	addCycle(client, 2, 14, "Song");
	const Json range = {{"start", 6 * g_quarterSamples}, {"end", 8 * g_quarterSamples}, {"tracks", {musical}}};
	run(client, "range.delete", range);
	CHECK(byNumber(musical) ==
		std::vector<Cycle>{
			{1, 8, 12, "Verse", ""}, {2, 8, 14, "Song", ""}, {3, 4, 6, "Verse", ""}, {4, 2, 6, "Song", ""}});
	run(client, "history.undo");
	CHECK(byNumber(musical) == std::vector<Cycle>{{1, 4, 12, "Verse", ""}, {2, 2, 14, "Song", ""}});

	// On a linear marker track the cycle marker's pieces are in samples, and stay where they are when the tempo
	// changes.
	const ObjectId linear = addMarkerTrack(client, {{"timeBase", "linear"}});
	addMarker(client,
		{{"track", linear}, {"type", "cycle"}, {"position", 4 * g_quarterSamples}, {"end", 12 * g_quarterSamples},
			{"name", "Linear"}});
	run(client, "range.cut",
		{{"start", 6 * g_quarterSamples}, {"end", 8 * g_quarterSamples}, {"tracks", {musical, linear}}});
	CHECK(byNumber(linear) == std::vector<Cycle>{{1, 8, 12, "Linear", ""}, {2, 4, 6, "Linear", ""}});
	const Json markers = run(client, "marker.list", {{"track", linear}}).at("markers");
	REQUIRE(markers.size() == 2);
	CHECK(markers[0].at("position") == 4 * g_quarterSamples);
	CHECK(markers[0].at("end") == 6 * g_quarterSamples);
	CHECK(markers[1].at("position") == 8 * g_quarterSamples);
	CHECK(markers[1].at("end") == 12 * g_quarterSamples);
	CHECK(byNumber(musical).size() == 4);
	run(client, "project.set", {{"tempoTrackActive", true}});
	run(client, "tempo.add", {{"position", 0}, {"bpm", 97.3}, {"ramp", false}});
	CHECK(byNumber(linear) == std::vector<Cycle>{{1, 8, 12, "Linear", ""}, {2, 4, 6, "Linear", ""}});
}

TEST_CASE("marker.put puts position marker N at the cursor, moving it or adding it", "[unit]")
{
	Engine engine;
	Client client(engine);

	// Without a marker track it adds one, then the marker with that number at the cursor, in one undo step.
	run(client, "transport.locate", {{"position", 2 * g_quarterSamples}});
	const auto steps = run(client, "history.get").at("steps").size();
	Json three = run(client, "marker.put", {{"number", 3}}).at("marker");
	CHECK(three.at("number") == 3);
	CHECK(three.at("type") == "position");
	CHECK(three.at("position") == 2 * g_ticksPerQuarter);
	CHECK(run(client, "history.get").at("steps").size() == steps + 1);
	CHECK(run(client, "project.get").at("activeMarkerTrack") == three.at("track"));

	// Again elsewhere, the same marker moves there and keeps its name; another number adds another marker.
	run(client, "marker.set", {{"marker", idOf(three)}, {"name", "Bridge"}});
	run(client, "transport.locate", {{"position", 6 * g_quarterSamples}});
	const Json moved = run(client, "marker.put", {{"number", 3}}).at("marker");
	CHECK(idOf(moved) == idOf(three));
	CHECK(moved.at("position") == 6 * g_ticksPerQuarter);
	CHECK(moved.at("name") == "Bridge");
	const Json one = run(client, "marker.put", {{"number", 1}}).at("marker");
	CHECK(idOf(one) != idOf(three));
	CHECK(one.at("position") == 6 * g_ticksPerQuarter);
	CHECK(markerNames(client).size() == 2);

	// Cycle markers with the number don't count; on another marker track (the active one now) it adds one there.
	addCycle(client, 0, 1);
	run(client, "transport.locate", {{"position", 8 * g_quarterSamples}});
	CHECK(idOf(run(client, "marker.put", {{"number", 1}}).at("marker")) == idOf(one));
	const ObjectId other = addMarkerTrack(client);
	const Json added = run(client, "marker.put", {{"number", 1}}).at("marker");
	CHECK(added.at("track") == other);
	CHECK(idOf(added) != idOf(one));
	const ObjectId first = one.at("track").get<ObjectId>();
	CHECK(idOf(run(client, "marker.put", {{"number", 1}, {"track", first}}).at("marker")) == idOf(one));
	CHECK_THAT(reject(client, "marker.put", {{"number", 0}}), ContainsSubstring("number"));
	CHECK_THAT(reject(client, "marker.put"), ContainsSubstring("number"));
}

TEST_CASE("every marker edit is one undo step that undo announces", "[unit]")
{
	Engine engine;
	Client client(engine);
	Client listener(engine);
	const ObjectId first = addMarkerTrack(client);
	const ObjectId second = addMarkerTrack(client);
	const Json empty = run(client, "project.get");
	const Json marker = addPosition(client, 1, "A");
	addCycle(client, 2, 4, "B");
	run(client, "marker.set",
		{{"marker", idOf(marker)}, {"name", "C"}, {"position", 3 * g_ticksPerQuarter}, {"number", 3}});
	run(client, "marker.renumber", {{"type", "position"}});
	run(client, "marker.activateTrack", {{"track", first}});
	run(client, "marker.set", {{"marker", idOf(marker)}, {"track", first}});
	const Json edited = run(client, "project.get");

	const Json history = run(client, "history.get");
	std::vector<std::string> actions;
	for (const Json& step : history.at("steps"))
		actions.push_back(step.at("action").get<std::string>());
	CHECK(actions ==
		std::vector<std::string>{"Add track", "Add track", "Add marker", "Add marker", "Change marker",
			"Renumber markers", "Activate marker track", "Change marker"});

	eventNames(listener);
	run(client, "history.undo", {{"steps", 6}});
	CHECK(run(client, "project.get") == empty);
	const std::vector<std::string> names = eventNames(listener);
	CHECK(std::count(names.begin(), names.end(), "marker.removed") == 2);
	CHECK(std::count(names.begin(), names.end(), "marker.trackActivated") == 1);
	CHECK(run(client, "project.get").at("activeMarkerTrack") == second);
	run(client, "history.redo", {{"steps", 6}});
	CHECK(run(client, "project.get") == edited);

	// Removing a track with markers is one step too, and undo brings back the markers.
	run(client, "track.remove", {{"track", first}});
	run(client, "history.undo");
	CHECK(run(client, "project.get") == edited);

	// Markers can be part of a transaction.
	run(client, "history.transaction",
		{{"description", "Song parts"},
			{"commands",
				{{{"command", "marker.add"}, {"parameters", {{"type", "cycle"}, {"position", 0}, {"end", 100}}}},
					{{"command", "marker.add"}, {"parameters", {{"position", 50}}}}}}});
	CHECK(run(client, "project.get").at("markers").size() == 4);
	run(client, "history.undo");
	CHECK(run(client, "project.get") == edited);
}

TEST_CASE("redo announces a marker track before activating it", "[unit]")
{
	Engine engine;
	Client client(engine);
	Client listener(engine);
	const ObjectId first = addMarkerTrack(client);
	run(client, "track.remove", {{"track", first}});
	run(client, "history.undo", {{"steps", 2}});
	eventNames(listener);
	for (const char* command : {"history.redo", "history.undo", "history.redo", "history.redo", "history.undo"})
	{
		INFO(command);
		run(client, command);
		// The track a client hears of as the active one is one it knows: added before, removed after.
		const std::vector<std::string> names = eventNames(listener);
		const auto activated = std::find(names.begin(), names.end(), "marker.trackActivated");
		REQUIRE(activated != names.end());
		const auto announcedBefore = [&names, activated](const char* name)
		{
			const auto found = std::find(names.begin(), names.end(), name);
			return found == names.end() || found < activated;
		};
		CHECK(announcedBefore("track.added"));
		CHECK(announcedBefore("track.removed"));
	}
}

TEST_CASE("markers are exported and imported as CSV files with their tracks, ids and times", "[integration]")
{
	const gnubase::test::TempDir dir;
	const std::string file = (dir.path() / "markers.csv").u8string();
	Engine engine;
	Client client(engine);
	const ObjectId song = addMarkerTrack(client, {{"name", "Song"}});
	addMarker(client, {{"track", song}, {"position", 4 * g_ticksPerQuarter}, {"name", "Verse"}});
	addMarker(client,
		{{"track", song}, {"type", "cycle"}, {"position", 8 * g_ticksPerQuarter}, {"end", (25 * g_ticksPerQuarter) / 2},
			{"name", "Chorus, \"big\""}, {"color", "#ff0000"}});
	addMarker(client, {{"track", song}, {"position", 2 * g_ticksPerQuarter}, {"name", "Intro\nslow"}, {"number", 5}});
	const ObjectId takes = addMarkerTrack(client, {{"name", "Takes"}, {"timeBase", "linear"}});
	addMarker(client, {{"track", takes}, {"position", 3 * g_quarterSamples}}); // 1.5 s at 48 kHz

	// Beats on musical tracks, seconds on linear ones; tracks in track order, markers in timeline order.
	CHECK(run(client, "marker.export", {{"path", file}}).at("markers") == 4);
	CHECK(gnubase::test::readText(dir.path() / "markers.csv") ==
		"Track Number,Track,Time Base,Type,ID,Position,End,Description,Color\r\n"
		"1,Song,Musical,Position,5,2.0,,\"Intro\nslow\",\r\n"
		"1,Song,Musical,Position,1,4.0,,Verse,\r\n"
		"1,Song,Musical,Cycle,1,8.0,12.5,\"Chorus, \"\"big\"\"\",#ff0000\r\n"
		"2,Takes,Linear,Position,1,1.5,,,\r\n");
	const Json before = run(client, "project.get");

	// Imported, each track in the file is a new marker track at the top; the active marker track stays.
	run(client, "project.new");
	const ObjectId old = addMarkerTrack(client, {{"name", "Old"}});
	addPosition(client, 1, "Old marker");
	const Json empty = run(client, "project.get");
	const Json imported = run(client, "marker.import", {{"path", file}});
	CHECK(imported.at("markers") == 4);
	REQUIRE(imported.at("tracks").size() == 2);
	const Json after = run(client, "project.get");
	REQUIRE(after.at("tracks").size() == 3);
	CHECK(after.at("tracks")[2].at("id") == old);
	CHECK(after.at("activeMarkerTrack") == old);
	for (size_t i = 0; i < 2; ++i)
	{
		const Json& track = after.at("tracks")[i];
		CHECK(track.at("id") == imported.at("tracks")[i]);
		for (const char* key : {"name", "type", "timeBase"})
			CHECK(track.at(key) == before.at("tracks")[i].at(key));
	}
	const auto markersOf = [](const Json& project, const Json& track)
	{
		std::vector<Json> markers;
		for (Json marker : project.at("markers"))
			if (marker.at("track") == track)
			{
				marker.erase("id");
				marker.erase("track");
				markers.push_back(marker);
			}
		std::sort(markers.begin(), markers.end(), [](const Json& a, const Json& b) { return a.dump() < b.dump(); });
		return markers;
	};
	for (size_t i = 0; i < 2; ++i)
		CHECK(markersOf(after, after.at("tracks")[i].at("id")) == markersOf(before, before.at("tracks")[i].at("id")));

	// Exported again, the imported tracks give the same file.
	const std::string again = (dir.path() / "again.csv").u8string();
	run(client, "marker.export", {{"path", again}, {"tracks", imported.at("tracks")}});
	CHECK(gnubase::test::readText(dir.path() / "again.csv") == gnubase::test::readText(dir.path() / "markers.csv"));

	// One undo step.
	CHECK(run(client, "history.get").at("steps").back().at("action") == "Import markers");
	run(client, "history.undo");
	CHECK(run(client, "project.get") == empty);

	// In a project without marker tracks, the first imported one becomes active.
	run(client, "project.new");
	const Json fresh = run(client, "marker.import", {{"path", file}});
	CHECK(run(client, "project.get").at("activeMarkerTrack") == fresh.at("tracks")[0]);
}

TEST_CASE("marker CSV files keep marker tracks with the same name apart", "[integration]")
{
	const gnubase::test::TempDir dir;
	const std::string file = (dir.path() / "markers.csv").u8string();
	Engine engine;
	Client client(engine);
	const ObjectId first = addMarkerTrack(client, {{"name", "Same"}});
	addMarker(client, {{"track", first}, {"position", g_ticksPerQuarter}, {"name", "A"}});
	const ObjectId second = addMarkerTrack(client, {{"name", "Same"}, {"timeBase", "linear"}});
	addMarker(client, {{"track", second}, {"position", g_quarterSamples}, {"name", "B"}});
	run(client, "marker.export", {{"path", file}});

	run(client, "project.new");
	const Json imported = run(client, "marker.import", {{"path", file}});
	REQUIRE(imported.at("tracks").size() == 2);
	CHECK(imported.at("markers") == 2);
	const Json tracks = run(client, "project.get").at("tracks");
	CHECK(tracks[0].at("name") == "Same");
	CHECK(tracks[0].at("timeBase") == "musical");
	CHECK(tracks[1].at("name") == "Same");
	CHECK(tracks[1].at("timeBase") == "linear");
	for (size_t i = 0; i < 2; ++i)
	{
		const Json list = run(client, "marker.list", {{"track", imported.at("tracks")[i]}}).at("markers");
		REQUIRE(list.size() == 1);
		CHECK(list[0].at("number") == 1);
		CHECK(list[0].at("name") == (i == 0 ? "A" : "B"));
	}

	const std::string again = (dir.path() / "again.csv").u8string();
	run(client, "marker.export", {{"path", again}});
	CHECK(gnubase::test::readText(dir.path() / "again.csv") == gnubase::test::readText(dir.path() / "markers.csv"));
}

TEST_CASE("marker CSV files from spreadsheets: columns by their header, in any order", "[integration]")
{
	const gnubase::test::TempDir dir;
	const std::filesystem::path path = dir.path() / "sheet.csv";
	// A byte order mark, LF line ends, columns in another order, one unknown and the optional ones left out.
	std::ofstream(path, std::ios::binary) << "\xEF\xBB\xBF"
										  << "Description,position,Type,End,Note\n"
										  << "Intro,1,position,,x\n"
										  << "Loop,2,CYCLE,3.5,\n"
										  << "\n";
	Engine engine;
	Client client(engine);
	const Json imported = run(client, "marker.import", {{"path", path.u8string()}});
	REQUIRE(imported.at("tracks").size() == 1);
	const Json track = run(client, "project.get").at("tracks")[0];
	CHECK(track.at("name") == "Markers");
	CHECK(track.at("timeBase") == "musical");
	const Json list = run(client, "marker.list").at("markers");
	REQUIRE(list.size() == 2);
	CHECK(list[0].at("name") == "Intro");
	CHECK(list[0].at("position") == g_ticksPerQuarter);
	CHECK(list[0].at("number") == 1);
	CHECK(list[1].at("name") == "Loop");
	CHECK(list[1].at("type") == "cycle");
	CHECK(list[1].at("position") == 2 * g_ticksPerQuarter);
	CHECK(list[1].at("end") == (7 * g_ticksPerQuarter) / 2);
	CHECK(list[1].at("number") == 1);
}

TEST_CASE("marker CSV files: the rows of one Track Number are one track with the name in spaces", "[integration]")
{
	const gnubase::test::TempDir dir;
	const std::filesystem::path path = dir.path() / "spaces.csv";
	std::ofstream(path, std::ios::binary) << "Track Number,Track,Position\n1,Verse,1\n1, Verse ,2\n";
	Engine engine;
	Client client(engine);
	const Json imported = run(client, "marker.import", {{"path", path.u8string()}});
	REQUIRE(imported.at("tracks").size() == 1);
	CHECK(imported.at("markers") == 2);
	CHECK(run(client, "project.get").at("tracks")[0].at("name") == "Verse");
}

TEST_CASE("marker files that can't be read or written change nothing", "[integration]")
{
	const gnubase::test::TempDir dir;
	Engine engine;
	Client client(engine);
	CHECK_THAT(reject(client, "marker.export", {{"path", (dir.path() / "none.csv").u8string()}}),
		ContainsSubstring("no marker track"));
	for (int i = 0; i < 9; ++i)
		addMarkerTrack(client);
	addPosition(client, 1, "A");
	const ObjectId audio = idOf(run(client, "track.add", {{"type", "audio"}}).at("track"));
	CHECK_THAT(reject(client, "marker.export", {{"path", (dir.path() / "a.csv").u8string()}, {"tracks", {audio}}}),
		ContainsSubstring("not a marker track"));
	CHECK_THAT(reject(client, "marker.export", {{"path", (dir.path() / "no" / "such" / "folder.csv").u8string()}}),
		ContainsSubstring("folder.csv"));
	const Json before = run(client, "project.get");

	const auto rejected = [&client, &dir](const std::string& name, const std::string& text)
	{
		const std::filesystem::path path = dir.path() / name;
		std::ofstream(path, std::ios::binary) << text;
		return reject(client, "marker.import", {{"path", path.u8string()}});
	};
	CHECK_THAT(reject(client, "marker.import", {{"path", (dir.path() / "missing.csv").u8string()}}),
		ContainsSubstring("missing.csv"));
	CHECK_THAT(rejected("empty.csv", ""), ContainsSubstring("Position"));
	CHECK_THAT(rejected("columns.csv", "Type,Description\nPosition,A\n"), ContainsSubstring("Position"));
	CHECK_THAT(rejected("number.csv", "Type,Position\nPosition,1\nPosition,abc\n"), ContainsSubstring("row 3"));
	CHECK_THAT(rejected("negative.csv", "Type,Position\nPosition,-1\n"), ContainsSubstring("row 2"));
	CHECK_THAT(rejected("type.csv", "Type,Position\nRange,1\n"), ContainsSubstring("row 2"));
	CHECK_THAT(rejected("end.csv", "Type,Position,End\nCycle,1,\n"), ContainsSubstring("row 2"));
	CHECK_THAT(rejected("track.csv", "Type,Position\nTrack,1\n"), ContainsSubstring("no marker fields"));
	CHECK_THAT(rejected("no-time.csv", "Type,Position\nPosition,\n"), ContainsSubstring("row 2"));
	CHECK_THAT(rejected("taken.csv", "Type,ID,Position\nPosition,1,1\nPosition,1,2\n"), ContainsSubstring("row 3"));
	CHECK_THAT(rejected("base.csv", "Time Base,Type,Position\nMusical,Position,1\nLinear,Position,2\n"),
		ContainsSubstring("row 3"));
	CHECK_THAT(rejected("tracknumber.csv", "Track Number,Position\n1,1\nx,2\n"), ContainsSubstring("row 3"));
	// Rows of one Track Number with different names, as a hand-edited or sorted file can have them.
	CHECK_THAT(rejected("names.csv", "Track Number,Track,Position\n1,A,1\n2,B,1\n1,C,2\n"),
		ContainsSubstring("row 4: the markers of a track must have one Track name"));
	// Names are compared as written, without the spaces around them: another case or an empty name is another name.
	CHECK_THAT(rejected("case.csv", "Track Number,Track,Position\n1,Verse,1\n1,verse,2\n"),
		ContainsSubstring("row 3: the markers of a track must have one Track name"));
	CHECK_THAT(rejected("unnamed.csv", "Track Number,Track,Position\n1,Verse,1\n1,,2\n"),
		ContainsSubstring("row 3: the markers of a track must have one Track name"));
	CHECK_THAT(rejected("quote.csv", "Type,Position,Description\nPosition,1,\"open\n"), ContainsSubstring("quote"));
	// A tenth marker track fits, an eleventh doesn't.
	CHECK_THAT(
		rejected("tracks.csv", "Track,Type,Position\nA,Position,1\nB,Position,1\n"), ContainsSubstring("at most 10"));
	CHECK(run(client, "project.get") == before);
}

TEST_CASE("marker CSV files preserve empty tracks beside populated tracks", "[integration]")
{
	const gnubase::test::TempDir dir;
	const auto path = dir.path() / "empty-tracks.csv";
	Engine engine;
	Client client(engine);
	addMarkerTrack(client, {{"name", "Same"}});
	const ObjectId filled = addMarkerTrack(client, {{"name", "Filled"}});
	addMarker(client, {{"track", filled}, {"position", g_ticksPerQuarter}, {"name", "Cue"}});
	addMarkerTrack(client, {{"name", "Same"}, {"timeBase", "linear"}});
	CHECK(run(client, "marker.export", {{"path", path.u8string()}}).at("markers") == 1);
	const std::string exported = gnubase::test::readText(path);
	CHECK_THAT(exported, ContainsSubstring("1,Same,Musical,Track,,,,,\r\n"));
	CHECK_THAT(exported, ContainsSubstring("3,Same,Linear,Track,,,,,\r\n"));
	run(client, "project.new");
	const Json before = run(client, "project.get");
	const Json imported = run(client, "marker.import", {{"path", path.u8string()}});
	REQUIRE(imported.at("tracks").size() == 3);
	CHECK(imported.at("markers") == 1);
	for (const size_t index : {size_t{0}, size_t{2}})
		CHECK(run(client, "marker.list", {{"track", imported.at("tracks")[index]}}).at("markers").empty());
	const auto again = dir.path() / "again.csv";
	run(client, "marker.export", {{"path", again.u8string()}});
	CHECK(gnubase::test::readText(again) == exported);
	run(client, "history.undo");
	CHECK(run(client, "project.get") == before);
	run(client, "history.redo");
	CHECK(run(client, "project.get").at("tracks").size() == 3);
}

TEST_CASE("marker CSV files accept semicolon sheets with decimal comma times", "[integration]")
{
	const gnubase::test::TempDir dir;
	const auto path = dir.path() / "decimal-comma.csv";
	std::ofstream(path, std::ios::binary) << "\xEF\xBB\xBF"
										  << "\"Description\";\"Position\";Type;End;Track;Time Base\r\n"
										  << "\"Verse; \"\"soft\"\"\";1,5;position;;Music;Musical\r\n"
										  << "Loop;2,25;cycle;3,5;Music;Musical\r\n"
										  << "Seconds;1,5;position;;Time;Linear\r\n";
	Engine engine;
	Client client(engine);
	const Json imported = run(client, "marker.import", {{"path", path.u8string()}});
	REQUIRE(imported.at("tracks").size() == 2);
	CHECK(imported.at("markers") == 3);
	const Json musical = run(client, "marker.list", {{"track", imported.at("tracks")[0]}}).at("markers");
	REQUIRE(musical.size() == 2);
	CHECK(musical[0].at("position") == (3 * g_ticksPerQuarter) / 2);
	CHECK(musical[0].at("name") == "Verse; \"soft\"");
	CHECK(musical[1].at("position") == (9 * g_ticksPerQuarter) / 4);
	CHECK(musical[1].at("end") == (7 * g_ticksPerQuarter) / 2);
	const Json linear = run(client, "marker.list", {{"track", imported.at("tracks")[1]}}).at("markers");
	CHECK(linear[0].at("position") == 72000);
}

TEST_CASE("marker CSV files can contain only empty tracks", "[integration]")
{
	const gnubase::test::TempDir dir;
	const auto path = dir.path() / "empty.csv";
	Engine engine;
	Client client(engine);
	addMarkerTrack(client, {{"name", "Empty"}, {"timeBase", "linear"}});
	CHECK(run(client, "marker.export", {{"path", path.u8string()}}).at("markers") == 0);
	run(client, "project.new");
	const Json imported = run(client, "marker.import", {{"path", path.u8string()}});
	REQUIRE(imported.at("tracks").size() == 1);
	CHECK(imported.at("markers") == 0);
	const Json track = run(client, "project.get").at("tracks")[0];
	CHECK(track.at("name") == "Empty");
	CHECK(track.at("timeBase") == "linear");
	CHECK(run(client, "marker.list").at("markers").empty());
}
