// SPDX-License-Identifier: GPL-3.0-or-later
// Track visibility in the engine (#166, docs/features/track-visibility.md): the tracks the project window hides
// (trackVisibility.get, trackVisibility.set), the visibility configurations, and the mixers that follow it.
#include "engine/document/serialize.h"
#include "engine/engine.h"
#include "testutils/moviefiles.h"
#include "testutils/testutils.h"

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <algorithm>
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

		// The new track and its channel (0 for none).
		std::pair<uint64_t, uint64_t> track(const std::string& type)
		{
			const Json added = call("track.add", {{"type", type}});
			const Json channel = added.value("channel", Json());
			return {
				added.at("track").at("id").get<uint64_t>(), channel.is_object() ? channel.at("id").get<uint64_t>() : 0};
		}

		Json visibility() { return call("trackVisibility.get"); }
		Json hidden() { return visibility().at("hidden"); }
		Json mixerHidden(const std::string& mixer) { return call("mixer.get", {{"mixer", mixer}}).at("hidden"); }

		uint64_t bus(const std::string& direction)
		{
			const Json project = call("project.get");
			for (const Json& bus : project.at("busses"))
				if (bus.at("direction") == direction)
					return bus.at("id").get<uint64_t>();
			FAIL("no " << direction << " bus");
		}

		engine::Engine engine;
		engine::Client client{engine};
	};

	Json sorted(std::vector<uint64_t> ids)
	{
		std::sort(ids.begin(), ids.end());
		return ids;
	}

	// The same for track type names, which a type filter's list holds.
	Json sortedTypes(std::vector<std::string> names)
	{
		std::sort(names.begin(), names.end());
		return names;
	}
}

TEST_CASE("track visibility hides tracks, saved with the project but not an undo step", "[unit]")
{
	Fixture f;
	std::mutex mutex;
	std::vector<Json> changes;
	const engine::Listener listener(f.engine,
		[&](const engine::Event& event)
		{
			const std::scoped_lock lock(mutex);
			if (event.name == "trackVisibility.changed")
				changes.push_back(event.data);
		});
	CHECK(f.visibility() ==
		Json{{"hidden", Json::array()}, {"sync", ""}, {"configurations", Json::array()}, {"configuration", ""},
			{"hiddenTypes", Json::array()}, {"modified", false}});
	const uint64_t a = f.track("audio").first;
	const uint64_t marker = f.track("marker").first;
	const uint64_t b = f.track("audio").first;

	// Tracks by id, sorted and once each, of any type.
	CHECK(f.call("trackVisibility.set", {{"hidden", {b, marker, b}}}).at("hidden") == Json{marker, b});
	CHECK(f.hidden() == Json{marker, b});
	{
		const std::scoped_lock lock(mutex);
		REQUIRE(changes.size() == 1);
		CHECK(changes[0].at("hidden") == Json{marker, b});
	}
	CHECK(f.call("project.get").at("trackVisibility").at("hidden") == Json{marker, b});
	CHECK_THAT(f.fails("trackVisibility.set", {{"hidden", {a, 9999}}}), ContainsSubstring("no track"));
	CHECK(f.hidden() == Json{marker, b});

	// Not an undo step: undo takes back the last track, which then no longer shows as hidden.
	f.call("history.undo");
	CHECK(f.hidden() == Json{marker});
	f.call("history.redo");
	CHECK(f.hidden() == Json{marker, b});

	// Saved with the project and loaded again, with the configurations.
	f.call("trackVisibility.set", {{"configurations", {{{"name", "Mix"}, {"hidden", {a}}}}}});
	const test::TempDir dir;
	const std::string file = (dir.path() / "visibility.dawproject").u8string();
	f.call("project.save", {{"path", file}});
	f.call("project.new");
	CHECK(f.hidden().empty());
	f.call("project.load", {{"path", file}});
	CHECK(f.hidden() == Json{marker, b});
	CHECK(f.visibility().at("configurations") == Json{{{"name", "Mix"}, {"hidden", {a}}}});
}

TEST_CASE("the lower zone's mixer and the synced mixer window follow the track visibility, and back", "[unit]")
{
	Fixture f;
	const auto [a, aChannel] = f.track("audio");
	const auto [b, bChannel] = f.track("instrument");
	const uint64_t marker = f.track("marker").first;
	const uint64_t output = f.bus("output");
	f.call("mixer.set", {{"mixer", "window1"}, {"hidden", {output}}});

	// The lower zone's mixer always follows: a hidden track's channel is hidden there; busses keep their state.
	f.call("mixer.set", {{"mixer", "lower"}, {"hidden", {output}}});
	f.call("trackVisibility.set", {{"hidden", {a, marker}}});
	CHECK(f.mixerHidden("lower") == sorted({aChannel, output}));
	CHECK(f.mixerHidden("window1") == Json{output}); // not synced
	f.call("mixer.set", {{"mixer", "lower"}, {"hidden", {bChannel}}});
	CHECK(f.hidden() == Json{b, marker}); // tracks without a channel keep theirs

	// Sync Visibility of Project and Mixer: the window takes the tracks' visibility at once.
	f.call("trackVisibility.set", {{"sync", "window1"}});
	CHECK(f.visibility().at("sync") == "window1");
	CHECK(f.mixerHidden("window1") == sorted({bChannel, output}));
	// Its Visibility tab hides tracks too, which the lower zone's mixer follows.
	f.call("mixer.set", {{"mixer", "window1"}, {"hidden", {aChannel}}});
	CHECK(f.hidden() == Json{a, marker});
	CHECK(f.mixerHidden("lower") == Json{aChannel});

	// Only one window at a time: the first one no longer follows.
	f.call("trackVisibility.set", {{"sync", "window2"}});
	f.call("trackVisibility.set", {{"hidden", Json::array()}});
	CHECK(f.mixerHidden("window1") == Json{aChannel});
	CHECK(f.mixerHidden("window2").empty());
	CHECK(f.mixerHidden("lower").empty());
	f.call("mixer.set", {{"mixer", "window1"}, {"hidden", {bChannel}}});
	CHECK(f.hidden().empty());
	f.call("trackVisibility.set", {{"sync", ""}});
	f.call("mixer.set", {{"mixer", "window2"}, {"hidden", {bChannel}}});
	CHECK(f.hidden().empty());
	CHECK_THAT(f.fails("trackVisibility.set", {{"sync", "lower"}}), ContainsSubstring("sync"));
}

// Link Mixer Windows (reference manual p. 462, #542): a track list change the synced window takes reaches the windows
// linked to it too, so that they keep counting the same channels.
TEST_CASE("a track list change reaches the windows linked to the synced mixer", "[unit]")
{
	Fixture f;
	const auto [a, aChannel] = f.track("audio");
	const auto [b, bChannel] = f.track("audio");
	f.call("mixer.set", {{"mixer", "window1"}, {"linked", true}});
	f.call("mixer.set", {{"mixer", "window2"}, {"linked", true}});
	f.call("trackVisibility.set", {{"sync", "window1"}});
	REQUIRE(f.mixerHidden("window1") == f.mixerHidden("window2"));

	// Hiding a track hides its channel in both linked windows.
	f.call("trackVisibility.set", {{"hidden", {a}}});
	CHECK(f.mixerHidden("window1") == Json{aChannel});
	CHECK(f.mixerHidden("window2") == Json{aChannel});

	// A window that isn't linked keeps its own channels.
	f.call("trackVisibility.set", {{"hidden", {b}}});
	CHECK(f.mixerHidden("window1") == Json{bChannel});
	CHECK(f.mixerHidden("window2") == Json{bChannel});
	CHECK(f.mixerHidden("window3").empty());
}

TEST_CASE("visibility configurations keep sets of hidden tracks to switch between", "[unit]")
{
	Fixture f;
	const uint64_t a = f.track("audio").first;
	const uint64_t b = f.track("audio").first;

	// Add Configuration: the tracks hidden now, under a name, which becomes the active one.
	f.call("trackVisibility.set", {{"hidden", {a}}});
	Json set = f.call("trackVisibility.set",
		{{"configurations", {{{"name", "Without A"}, {"hidden", {a}}}}}, {"configuration", "Without A"}});
	CHECK(set.at("configuration") == "Without A");
	CHECK(set.at("modified") == false);

	// A change shows as modified until Update Configuration takes it.
	set = f.call("trackVisibility.set", {{"hidden", {a, b}}});
	CHECK(set.at("configuration") == "Without A");
	CHECK(set.at("modified") == true);
	f.call("trackVisibility.set", {{"configurations", {{{"name", "Without A"}, {"hidden", {a, b}}}}}});
	CHECK(f.visibility().at("modified") == false);

	// Choosing a configuration applies its hidden tracks.
	f.call("trackVisibility.set",
		{{"configurations",
			 {{{"name", "Without A"}, {"hidden", {a, b}}}, {{"name", "All"}, {"hidden", Json::array()}}}},
			{"configuration", "All"}});
	CHECK(f.hidden().empty());
	set = f.call("trackVisibility.set", {{"configuration", "Without A"}});
	CHECK(set.at("hidden") == Json{a, b});
	CHECK(set.at("modified") == false);

	// Names are unique and not empty; the active one is one of them.
	CHECK_THAT(f.fails("trackVisibility.set",
				   {{"configurations",
					   {{{"name", "X"}, {"hidden", Json::array()}}, {{"name", "X"}, {"hidden", Json::array()}}}}}),
		ContainsSubstring("X"));
	CHECK_THAT(f.fails("trackVisibility.set", {{"configurations", {{{"name", ""}, {"hidden", Json::array()}}}}}),
		ContainsSubstring("name"));
	CHECK_THAT(f.fails("trackVisibility.set", {{"configuration", "Nope"}}), ContainsSubstring("Nope"));
	CHECK_THAT(f.fails("trackVisibility.set", {{"configurations", {{{"name", "Y"}, {"hidden", {9999}}}}}}),
		ContainsSubstring("no track"));

	// Delete Configuration: without the active one, none is active; the tracks stay as they are.
	set = f.call("trackVisibility.set", {{"configurations", {{{"name", "All"}, {"hidden", Json::array()}}}}});
	CHECK(set.at("configuration") == "");
	CHECK(set.at("hidden") == Json{a, b});

	// A configuration's tracks that are gone don't show, nor count as a change.
	f.call("trackVisibility.set",
		{{"configurations", {{{"name", "All"}, {"hidden", Json::array()}}, {{"name", "B"}, {"hidden", {b}}}}},
			{"configuration", "B"}});
	f.call("track.remove", {{"track", b}});
	CHECK(f.visibility().at("configurations").at(1).at("hidden").empty());
	CHECK(f.visibility().at("modified") == false);
}

// #906: a hidden folder hides the tracks inside it everywhere: trackVisibility.set takes them into hidden, the mixers
// that follow hide their channels, and hiding the folder's group channel in a mixer that follows hides them too.
TEST_CASE("a hidden folder hides the tracks inside it in the mixers that follow, both ways", "[unit]")
{
	Fixture f;
	// A track and a folder in a folder with a group channel, and a track in the nested one.
	const Json band = f.call("track.add", {{"type", "folder"}, {"groupChannel", true}, {"name", "Band"}});
	const uint64_t folder = band.at("track").at("id").get<uint64_t>();
	const uint64_t group = band.at("channel").at("id").get<uint64_t>();
	const auto [guitar, guitarChannel] = f.track("audio");
	f.call("track.move", {{"track", guitar}, {"parent", folder}, {"index", 0}});
	const uint64_t nested = f.call("track.add", {{"type", "folder"}, {"parent", folder}, {"index", 1}})
								.at("track")
								.at("id")
								.get<uint64_t>();
	const auto [keys, keysChannel] = f.track("instrument");
	f.call("track.move", {{"track", keys}, {"parent", nested}, {"index", 0}});

	// trackVisibility.set with the folder alone takes the tracks inside it into hidden, nested ones too, and the
	// lower zone's mixer hides their channels.
	f.call("trackVisibility.set", {{"hidden", {folder}}});
	CHECK(f.hidden() == sorted({folder, nested, guitar, keys}));
	CHECK(f.mixerHidden("lower") == sorted({group, guitarChannel, keysChannel}));

	// A synced window follows the same way.
	f.call("trackVisibility.set", {{"sync", "window1"}, {"hidden", Json::array()}});
	REQUIRE(f.hidden().empty());
	REQUIRE(f.mixerHidden("lower").empty());
	REQUIRE(f.mixerHidden("window1").empty());
	f.call("trackVisibility.set", {{"hidden", {folder}}});
	CHECK(f.mixerHidden("window1") == sorted({group, guitarChannel, keysChannel}));

	// Hiding the folder's group channel in a mixer that follows hides the tracks inside it too, and the mixers that
	// follow hide their channels.
	f.call("trackVisibility.set", {{"hidden", Json::array()}});
	REQUIRE(f.mixerHidden("window1").empty());
	f.call("mixer.set", {{"mixer", "window1"}, {"hidden", {group}}});
	CHECK(f.hidden() == sorted({folder, nested, guitar, keys}));
	CHECK(f.mixerHidden("window1") == sorted({group, guitarChannel, keysChannel}));
	CHECK(f.mixerHidden("lower") == sorted({group, guitarChannel, keysChannel}));

	// Showing an inside track's channel while its folder stays hidden shows it not: the folder hides it again.
	f.call("mixer.set", {{"mixer", "lower"}, {"hidden", sorted({group, keysChannel})}});
	CHECK(f.hidden() == sorted({folder, nested, guitar, keys}));
	CHECK(f.mixerHidden("lower") == sorted({group, guitarChannel, keysChannel}));

	// Showing the folder's group channel again shows the tracks inside it too, and the mixers that follow show their
	// channels (#1366).
	f.call("mixer.set", {{"mixer", "window1"}, {"hidden", sorted({guitarChannel, keysChannel})}});
	CHECK(f.hidden().empty());
	CHECK(f.mixerHidden("window1").empty());
	CHECK(f.mixerHidden("lower").empty());

	// A configuration with the folder keeps the tracks inside it with it, and applying it hides them.
	f.call("trackVisibility.set", {{"sync", ""}, {"hidden", Json::array()}});
	f.call("trackVisibility.set",
		{{"configurations", {{{"name", "Without Band"}, {"hidden", {folder}}}}}, {"configuration", "Without Band"}});
	CHECK(f.hidden() == sorted({folder, nested, guitar, keys}));
	CHECK(f.visibility().at("configurations") ==
		Json{{{"name", "Without Band"}, {"hidden", sorted({folder, nested, guitar, keys})}}});

	// A track that joins the folder later is the configuration's too, which doesn't show as modified once it is applied
	// (#1366, #1475).
	f.call("trackVisibility.set", {{"hidden", Json::array()}});
	const uint64_t drums =
		f.call("track.add", {{"type", "audio"}, {"parent", folder}, {"index", 0}}).at("track").at("id").get<uint64_t>();
	const Json applied = f.call("trackVisibility.set", {{"configuration", "Without Band"}});
	CHECK(applied.at("hidden") == sorted({folder, nested, guitar, keys, drums}));
	CHECK(applied.at("modified") == false);
	CHECK(applied.at("configurations") ==
		Json{{{"name", "Without Band"}, {"hidden", sorted({folder, nested, guitar, keys, drums})}}});
}

// #906: what a file has for the track visibility is checked on load as trackVisibility.set checks it: an unknown sync,
// names that are empty or there twice, an active name that isn't there and ids that aren't tracks don't come in, and
// a hidden folder comes in with the tracks inside it.
TEST_CASE("the track visibility from a file is checked like trackVisibility.set checks it", "[unit]")
{
	Fixture f;
	const Json band = f.call("track.add", {{"type", "folder"}, {"groupChannel", true}});
	const uint64_t folder = band.at("track").at("id").get<uint64_t>();
	const uint64_t group = band.at("channel").at("id").get<uint64_t>();
	const auto [guitar, guitarChannel] = f.track("audio");
	f.call("track.move", {{"track", guitar}, {"parent", folder}, {"index", 0}});
	const test::TempDir dir;
	const std::string file = (dir.path() / "visibility.dawproject").u8string();
	f.call("project.save", {{"path", file}});

	// A hand-edited file: a sync that isn't a mixer window, configurations without a name and with a name twice, an
	// active one that isn't there, ids that aren't tracks and that aren't ids, and a folder without its inside.
	std::map<std::string, std::string> entries = test::readZip(file);
	Json extension = Json::parse(entries.at("gnubase.json"));
	Json& visibility = extension.at("project").at("trackVisibility");
	visibility["hidden"] = {folder, 9999, "x"};
	visibility["sync"] = "bogus";
	visibility["configurations"] = {{{"name", ""}, {"hidden", Json::array()}}, {{"name", "One"}, {"hidden", {folder}}},
		{{"name", "One"}, {"hidden", Json::array()}}, {{"name", "Two"}, {"hidden", {9999, guitar}}}};
	visibility["configuration"] = "Nope";
	entries["gnubase.json"] = extension.dump();
	test::writeZip(file, entries);

	f.call("project.load", {{"path", file}});
	CHECK(f.visibility().at("sync") == "");
	CHECK(f.hidden() == sorted({folder, guitar}));
	CHECK(f.visibility().at("configurations") ==
		Json{{{"name", "One"}, {"hidden", sorted({folder, guitar})}}, {{"name", "Two"}, {"hidden", Json{guitar}}}});
	CHECK(f.visibility().at("configuration") == "");
	// The unknown sync didn't make a mixer view of its own, which the project would save.
	CHECK(!f.call("project.get").at("mixers").contains("bogus"));
	// The lower zone's mixer follows the loaded visibility, with the tracks that joined it from their folder (#1366).
	CHECK(f.mixerHidden("lower") == sorted({group, guitarChannel}));

	// Values of the wrong JSON types are left out, not refused.
	CHECK_NOTHROW(engine::trackVisibilityFromJson(
		Json{{"hidden", 5}, {"sync", 3}, {"configurations", "x"}, {"configuration", 7}}));
	const engine::TrackVisibility none = engine::trackVisibilityFromJson(
		Json{{"hidden", "x"}, {"sync", 3}, {"configurations", {7, {{"name", 1}}}}, {"configuration", 7}});
	CHECK(none.hidden.empty());
	CHECK(none.sync.empty());
	CHECK(none.configurations.size() == 2);
	CHECK(none.configurations.at(0).name.empty());
	CHECK(none.configuration.empty());
}

// #1475: a track that joins a hidden folder later, by track.add or track.move, hides with it right away: it joins
// hidden and the configurations with the folder, and the mixers that follow hide its channel, so the active
// configuration doesn't show as modified, nor after a mixer.set on a mixer that follows.
TEST_CASE("a track that joins a hidden folder later hides with it right away", "[unit]")
{
	Fixture f;
	const Json band = f.call("track.add", {{"type", "folder"}, {"groupChannel", true}, {"name", "Band"}});
	const uint64_t folder = band.at("track").at("id").get<uint64_t>();
	const uint64_t group = band.at("channel").at("id").get<uint64_t>();
	f.call("trackVisibility.set",
		{{"configurations", {{{"name", "Without Band"}, {"hidden", {folder}}}}}, {"configuration", "Without Band"}});
	REQUIRE(f.hidden() == Json{folder});

	const Json added = f.call("track.add", {{"type", "audio"}, {"parent", folder}, {"index", 0}});
	const uint64_t drums = added.at("track").at("id").get<uint64_t>();
	const uint64_t drumsChannel = added.at("channel").at("id").get<uint64_t>();
	CHECK(f.hidden() == sorted({folder, drums}));
	CHECK(f.visibility().at("modified") == false);
	CHECK(f.visibility().at("configurations").at(0).at("hidden") == sorted({folder, drums}));
	CHECK(f.mixerHidden("lower") == sorted({group, drumsChannel}));

	const auto [bass, bassChannel] = f.track("audio");
	f.call("track.move", {{"track", bass}, {"parent", folder}, {"index", 0}});
	CHECK(f.hidden() == sorted({folder, drums, bass}));
	CHECK(f.visibility().at("modified") == false);
	CHECK(f.mixerHidden("lower") == sorted({group, drumsChannel, bassChannel}));

	// A mixer.set on a mixer that follows that changes only its filter changes nothing of the track visibility.
	f.call("mixer.set", {{"mixer", "lower"}, {"hiddenTypes", {"effect"}}});
	CHECK(f.hidden() == sorted({folder, drums, bass}));
	CHECK(f.visibility().at("modified") == false);

	// Undoing the move takes the track out of the folder, and it shows again with its channel; redoing it hides it
	// again (#1533).
	f.call("history.undo");
	CHECK(f.hidden() == sorted({folder, drums}));
	CHECK(f.mixerHidden("lower") == sorted({group, drumsChannel}));
	f.call("history.redo");
	CHECK(f.hidden() == sorted({folder, drums, bass}));
	CHECK(f.visibility().at("modified") == false);
}

// #1475: applying a configuration keeps the ids of removed tracks in it, so that undoing the removal brings the track
// back into it, hidden: announced, and with its channel hidden in the mixers that follow.
TEST_CASE("applying a configuration keeps the tracks that are removed for undo", "[unit]")
{
	Fixture f;
	std::mutex mutex;
	std::vector<Json> changes;
	const engine::Listener listener(f.engine,
		[&](const engine::Event& event)
		{
			const std::scoped_lock lock(mutex);
			if (event.name == "trackVisibility.changed")
				changes.push_back(event.data);
		});
	const auto [b, bChannel] = f.track("audio");
	f.call("trackVisibility.set", {{"configurations", {{{"name", "Without B"}, {"hidden", {b}}}}}});
	f.call("track.remove", {{"track", b}});
	const Json applied = f.call("trackVisibility.set", {{"configuration", "Without B"}});
	CHECK(applied.at("hidden").empty());
	CHECK(applied.at("modified") == false);
	{
		const std::scoped_lock lock(mutex);
		changes.clear();
	}

	f.call("history.undo");
	const Json visibility = f.visibility();
	CHECK(visibility.at("configurations").at(0).at("hidden") == Json{b});
	CHECK(visibility.at("hidden") == Json{b});
	CHECK(visibility.at("modified") == false);
	{
		const std::scoped_lock lock(mutex);
		REQUIRE(changes.size() == 1);
		CHECK(changes[0].at("hidden") == Json{b});
	}
	CHECK(f.mixerHidden("lower") == Json{bChannel});

	// The lower zone's mixer hides the channel, so a mixer.set that changes only its filter leaves the track hidden.
	f.call("mixer.set", {{"mixer", "lower"}, {"hiddenTypes", {"effect"}}});
	CHECK(f.hidden() == Json{b});
	CHECK(f.visibility().at("modified") == false);
}

// #1475: an undo step that puts a track back into a folder hidden since hides it with the folder, with its channel.
TEST_CASE("a track that an undo step puts into a hidden folder hides with it", "[unit]")
{
	Fixture f;
	const Json band = f.call("track.add", {{"type", "folder"}, {"groupChannel", true}, {"name", "Band"}});
	const uint64_t folder = band.at("track").at("id").get<uint64_t>();
	const uint64_t group = band.at("channel").at("id").get<uint64_t>();
	const Json added = f.call("track.add", {{"type", "audio"}, {"parent", folder}, {"index", 0}});
	const uint64_t drums = added.at("track").at("id").get<uint64_t>();
	const uint64_t drumsChannel = added.at("channel").at("id").get<uint64_t>();
	f.call("track.move", {{"track", drums}, {"parent", 0}, {"index", 0}});
	f.call("trackVisibility.set",
		{{"configurations", {{{"name", "Without Band"}, {"hidden", {folder}}}}}, {"configuration", "Without Band"}});
	REQUIRE(f.hidden() == Json{folder});

	f.call("history.undo");
	CHECK(f.hidden() == sorted({folder, drums}));
	CHECK(f.visibility().at("configurations").at(0).at("hidden") == sorted({folder, drums}));
	CHECK(f.visibility().at("modified") == false);
	CHECK(f.mixerHidden("lower") == sorted({group, drumsChannel}));
}

// #1533: a track that leaves a hidden folder leaves hidden and the configurations with the folder, as the folder
// brought it in: by track.move, or by an undo or redo step.
TEST_CASE("a track that leaves a hidden folder shows again", "[unit]")
{
	Fixture f;
	const uint64_t folder = f.call("track.add", {{"type", "folder"}}).at("track").at("id").get<uint64_t>();
	const auto [drums, drumsChannel] = f.track("audio");
	const uint64_t other = f.track("audio").first;

	// A configuration that hides the folder and isn't the active one: a track dragged into the folder and back by
	// undo isn't the configuration's, so applying it later hides the folder alone.
	f.call("trackVisibility.set",
		{{"configurations",
			 {{{"name", "Without Band"}, {"hidden", {folder}}}, {{"name", "Without Other"}, {"hidden", {other}}}}},
			{"configuration", "Without Other"}});
	f.call("track.move", {{"track", drums}, {"parent", folder}, {"index", 0}});
	CHECK(f.visibility().at("configurations").at(0).at("hidden") == sorted({folder, drums}));
	f.call("history.undo");
	CHECK(f.visibility().at("configurations").at(0).at("hidden") == Json{folder});
	CHECK(f.call("trackVisibility.set", {{"configuration", "Without Band"}}).at("hidden") == Json{folder});
	CHECK(f.mixerHidden("lower").empty());

	// A track moved out of a folder that is hidden then: undoing the move hides it with the folder, redoing it shows
	// it again, as before the undo.
	f.call("track.move", {{"track", drums}, {"parent", folder}, {"index", 0}});
	REQUIRE(f.hidden() == sorted({folder, drums}));
	f.call("trackVisibility.set", {{"hidden", Json::array()}});
	f.call("track.move", {{"track", drums}, {"parent", 0}, {"index", 0}});
	f.call("trackVisibility.set", {{"hidden", {folder}}});
	f.call("history.undo");
	CHECK(f.hidden() == sorted({folder, drums}));
	CHECK(f.mixerHidden("lower") == Json{drumsChannel});
	f.call("history.redo");
	CHECK(f.hidden() == Json{folder});
	CHECK(f.mixerHidden("lower").empty());

	// Moved out by track.move, it shows too; a track hidden on its own stays hidden wherever it goes.
	f.call("track.move", {{"track", drums}, {"parent", folder}, {"index", 0}});
	REQUIRE(f.hidden() == sorted({folder, drums}));
	f.call("track.move", {{"track", drums}, {"parent", 0}, {"index", 0}});
	CHECK(f.hidden() == Json{folder});
	f.call("trackVisibility.set", {{"hidden", {other}}});
	f.call("track.move", {{"track", other}, {"parent", folder}, {"index", 0}});
	f.call("track.move", {{"track", other}, {"parent", 0}, {"index", 0}});
	CHECK(f.hidden() == Json{other});
}

// #1539: after an edit, the mixers that follow sync, and trackVisibility.changed goes out when what
// trackVisibility.get returns changed: a hidden folder that gets a group channel later, a hidden track removed.
TEST_CASE("an edit that changes what the track visibility hides announces it and syncs the mixers", "[unit]")
{
	Fixture f;
	std::mutex mutex;
	std::vector<Json> changes;
	const engine::Listener listener(f.engine,
		[&](const engine::Event& event)
		{
			const std::scoped_lock lock(mutex);
			if (event.name == "trackVisibility.changed")
				changes.push_back(event.data);
		});
	const uint64_t folder = f.call("track.add", {{"type", "folder"}}).at("track").at("id").get<uint64_t>();
	const auto [b, bChannel] = f.track("audio");
	f.call("trackVisibility.set",
		{{"configurations", {{{"name", "Hidden"}, {"hidden", {folder, b}}}}}, {"configuration", "Hidden"}});
	REQUIRE(f.mixerHidden("lower") == Json{bChannel});

	// The folder's new group channel is hidden in the lower zone's mixer, so a mixer.set there leaves the folder
	// hidden.
	f.call("track.set", {{"track", folder}, {"groupChannel", true}});
	const Json lower = f.mixerHidden("lower");
	CHECK(lower.size() == 2);
	CHECK(std::find(lower.begin(), lower.end(), Json(bChannel)) != lower.end());
	f.call("mixer.set", {{"mixer", "lower"}, {"hiddenTypes", {"effect"}}});
	CHECK(f.hidden() == sorted({folder, b}));
	CHECK(f.visibility().at("modified") == false);

	// Removing a hidden track changes what trackVisibility.get returns, which is announced.
	{
		const std::scoped_lock lock(mutex);
		changes.clear();
	}
	f.call("track.remove", {{"track", b}});
	{
		const std::scoped_lock lock(mutex);
		REQUIRE(changes.size() == 1);
		CHECK(changes[0].at("hidden") == Json{folder});
	}
}

// #1539: applying a configuration in a transaction, after a track joined one of its folders, hides that track too.
TEST_CASE("a configuration applied in a transaction hides the tracks that joined its folders", "[unit]")
{
	Fixture f;
	const uint64_t folder = f.call("track.add", {{"type", "folder"}}).at("track").at("id").get<uint64_t>();
	f.call("trackVisibility.set", {{"configurations", {{{"name", "Without Band"}, {"hidden", {folder}}}}}});
	const Json result = f.call("history.transaction",
		{{"description", "Add and hide"},
			{"commands",
				{{{"command", "track.add"}, {"parameters", {{"type", "audio"}, {"parent", folder}, {"index", 0}}}},
					{{"command", "trackVisibility.set"}, {"parameters", {{"configuration", "Without Band"}}}}}}});
	const uint64_t drums = result.at("results").at(0).at("track").at("id").get<uint64_t>();
	CHECK(result.at("results").at(1).at("hidden") == sorted({folder, drums}));
	CHECK(f.hidden() == sorted({folder, drums}));
}

// #1622: Add, Update and Rename Configuration send the list under a name the project may not have yet: a track hidden
// on its own inside a hidden folder stays the configuration's when it leaves the folder, as it stays hidden.
TEST_CASE("a new or renamed configuration keeps the tracks hidden on their own inside its folders", "[unit]")
{
	Fixture f;
	const uint64_t folder = f.call("track.add", {{"type", "folder"}}).at("track").at("id").get<uint64_t>();
	const uint64_t drums =
		f.call("track.add", {{"type", "audio"}, {"parent", folder}, {"index", 0}}).at("track").at("id").get<uint64_t>();
	const uint64_t other = f.track("audio").first;
	f.call("trackVisibility.set", {{"hidden", {drums}}});
	f.call("trackVisibility.set", {{"hidden", {folder, drums}}});
	const Json both = sorted({folder, drums});
	const auto moveDrums = [&](uint64_t parent)
	{ f.call("track.move", {{"track", drums}, {"parent", parent}, {"index", 0}}); };

	// Add Configuration, as the UI sends it.
	f.call("trackVisibility.set",
		{{"configurations", {{{"name", "Mix"}, {"hidden", both}}}}, {"configuration", "Mix"}, {"hidden", both}});
	moveDrums(0);
	CHECK(f.hidden() == both);
	CHECK(f.visibility().at("configurations").at(0).at("hidden") == both);
	CHECK(f.visibility().at("modified") == false);

	// Rename Configuration of the active one, unmodified and modified.
	moveDrums(folder);
	f.call("trackVisibility.set",
		{{"configurations", {{{"name", "Renamed"}, {"hidden", both}}}}, {"configuration", "Renamed"},
			{"hidden", both}});
	moveDrums(0);
	CHECK(f.visibility().at("configurations").at(0).at("hidden") == both);
	CHECK(f.visibility().at("modified") == false);
	moveDrums(folder);
	f.call("trackVisibility.set", {{"hidden", {other}}});
	f.call("trackVisibility.set",
		{{"configurations", {{{"name", "Again"}, {"hidden", both}}}}, {"configuration", "Again"}, {"hidden", {other}}});
	moveDrums(0);
	CHECK(f.call("trackVisibility.set", {{"configuration", "Again"}}).at("hidden") == both);

	// Update Configuration takes the form of the tracks hidden now: drums only with the folder.
	moveDrums(folder);
	f.call("trackVisibility.set", {{"hidden", Json::array()}});
	f.call("trackVisibility.set", {{"hidden", {folder}}});
	f.call("trackVisibility.set", {{"configurations", {{{"name", "Again"}, {"hidden", both}}}}});
	moveDrums(0);
	CHECK(f.hidden() == Json{folder});
	CHECK(f.visibility().at("configurations").at(0).at("hidden") == Json{folder});
	CHECK(f.visibility().at("modified") == false);
}

// #1622: a trackVisibility.set in a transaction after a track edit that changes what the visibility hides announces
// trackVisibility.changed once, with what the whole transaction left.
TEST_CASE("a transaction announces the track visibility once", "[unit]")
{
	Fixture f;
	std::mutex mutex;
	std::vector<Json> changes;
	const engine::Listener listener(f.engine,
		[&](const engine::Event& event)
		{
			const std::scoped_lock lock(mutex);
			if (event.name == "trackVisibility.changed")
				changes.push_back(event.data);
		});
	const uint64_t folder = f.call("track.add", {{"type", "folder"}}).at("track").at("id").get<uint64_t>();
	const uint64_t other = f.track("audio").first;
	f.call("trackVisibility.set", {{"hidden", {folder}}});
	{
		const std::scoped_lock lock(mutex);
		changes.clear();
	}
	const Json result = f.call("history.transaction",
		{{"description", "Add and hide"},
			{"commands",
				{{{"command", "track.add"}, {"parameters", {{"type", "audio"}, {"parent", folder}, {"index", 0}}}},
					{{"command", "trackVisibility.set"}, {"parameters", {{"hidden", {folder, other}}}}}}}});
	const uint64_t drums = result.at("results").at(0).at("track").at("id").get<uint64_t>();
	const std::scoped_lock lock(mutex);
	REQUIRE(changes.size() == 1);
	CHECK(changes[0].at("hidden") == sorted({folder, drums, other}));
}

// #1759: once however many trackVisibility.set the transaction has, while its track edits change what the visibility
// it left hides; otherwise each trackVisibility.set in it announces it on its own, and the track edits don't.
TEST_CASE("a transaction announces the track visibility once only when its track edits change what it hides", "[unit]")
{
	Fixture f;
	std::mutex mutex;
	std::vector<Json> changes;
	const engine::Listener listener(f.engine,
		[&](const engine::Event& event)
		{
			const std::scoped_lock lock(mutex);
			if (event.name == "trackVisibility.changed")
				changes.push_back(event.data);
		});
	const uint64_t folder = f.call("track.add", {{"type", "folder"}}).at("track").at("id").get<uint64_t>();
	const uint64_t other = f.track("audio").first;
	f.call("trackVisibility.set", {{"hidden", {folder}}});
	const auto announced = [&]
	{
		const std::scoped_lock lock(mutex);
		std::vector<Json> result;
		std::swap(result, changes);
		return result;
	};
	const Json addIntoFolder = {
		{"command", "track.add"}, {"parameters", {{"type", "audio"}, {"parent", folder}, {"index", 0}}}};
	announced();

	// The folder hidden in the end, with the track that joined it: once, with what the transaction left.
	const Json result = f.call("history.transaction",
		{{"description", "Add and hide twice"},
			{"commands",
				{addIntoFolder, {{"command", "trackVisibility.set"}, {"parameters", {{"hidden", {other}}}}},
					{{"command", "trackVisibility.set"}, {"parameters", {{"hidden", {folder}}}}}}}});
	const uint64_t drums = result.at("results").at(0).at("track").at("id").get<uint64_t>();
	const std::vector<Json> once = announced();
	REQUIRE(once.size() == 1);
	CHECK(once[0].at("hidden") == sorted({folder, drums}));

	// Every track shown in the end: each trackVisibility.set announces it, the track edit doesn't.
	f.call("history.transaction",
		{{"description", "Add and show"},
			{"commands",
				{addIntoFolder, {{"command", "trackVisibility.set"}, {"parameters", {{"hidden", {other}}}}},
					{{"command", "trackVisibility.set"}, {"parameters", {{"hidden", Json::array()}}}}}}});
	const std::vector<Json> twice = announced();
	REQUIRE(twice.size() == 2);
	CHECK(twice[0].at("hidden") == Json{other});
	CHECK(twice[1].at("hidden") == Json::array());
}

// #1809: a mixer.set on the lower zone's mixer that changes the hidden tracks announces trackVisibility.changed on
// its own; after a track edit that changes what the visibility hides, the transaction announces it once.
TEST_CASE("a mixer.set announces the track visibility in a transaction as the docs say", "[unit]")
{
	Fixture f;
	std::mutex mutex;
	std::vector<Json> changes;
	const engine::Listener listener(f.engine,
		[&](const engine::Event& event)
		{
			const std::scoped_lock lock(mutex);
			if (event.name == "trackVisibility.changed")
				changes.push_back(event.data);
		});
	const uint64_t folder = f.call("track.add", {{"type", "folder"}}).at("track").at("id").get<uint64_t>();
	const auto [a, aChannel] = f.track("audio");
	const auto [b, bChannel] = f.track("audio");
	f.call("trackVisibility.set", {{"hidden", {folder}}});
	const auto announced = [&]
	{
		const std::scoped_lock lock(mutex);
		std::vector<Json> result;
		std::swap(result, changes);
		return result;
	};
	announced();

	// No track edit: each mixer.set announces it on its own.
	f.call("history.transaction",
		{{"description", "Hide two"},
			{"commands",
				{{{"command", "mixer.set"}, {"parameters", {{"mixer", "lower"}, {"hidden", {aChannel}}}}},
					{{"command", "mixer.set"},
						{"parameters", {{"mixer", "lower"}, {"hidden", sorted({aChannel, bChannel})}}}}}}});
	const std::vector<Json> twice = announced();
	REQUIRE(twice.size() == 2);
	CHECK(twice[0].at("hidden") == sorted({folder, a}));
	CHECK(twice[1].at("hidden") == sorted({folder, a, b}));

	// A track edit into the hidden folder changes what the visibility hides: once, with what the transaction left.
	f.call("mixer.set", {{"mixer", "lower"}, {"hidden", std::vector<uint64_t>{}}});
	announced();
	const Json result = f.call("history.transaction",
		{{"description", "Add and hide"},
			{"commands",
				{{{"command", "track.add"}, {"parameters", {{"type", "audio"}, {"parent", folder}, {"index", 0}}}},
					{{"command", "mixer.set"}, {"parameters", {{"mixer", "lower"}, {"hidden", {aChannel}}}}}}}});
	const uint64_t drums = result.at("results").at(0).at("track").at("id").get<uint64_t>();
	const std::vector<Json> once = announced();
	REQUIRE(once.size() == 1);
	CHECK(once[0].at("hidden") == sorted({folder, drums, a}));
}

// #1694: one trackVisibility.set that drops the active configuration and adds several gives none of them the active
// one's tracks hidden on their own: only the one new name that replaces it is its rename.
TEST_CASE("only the one configuration that replaces the active one takes its own hidden tracks", "[unit]")
{
	Fixture f;
	const uint64_t folder = f.call("track.add", {{"type", "folder"}}).at("track").at("id").get<uint64_t>();
	const uint64_t drums =
		f.call("track.add", {{"type", "audio"}, {"parent", folder}, {"index", 0}}).at("track").at("id").get<uint64_t>();
	const uint64_t other = f.track("audio").first;
	const Json both = sorted({folder, drums});
	f.call("trackVisibility.set", {{"hidden", {drums}}});
	f.call("trackVisibility.set", {{"hidden", both}});
	f.call("trackVisibility.set",
		{{"configurations", {{{"name", "Mix"}, {"hidden", both}}}}, {"configuration", "Mix"}, {"hidden", both}});
	f.call("trackVisibility.set", {{"hidden", {other}}});

	f.call("trackVisibility.set",
		{{"configurations", {{{"name", "One"}, {"hidden", both}}, {{"name", "Two"}, {"hidden", both}}}}});
	f.call("track.move", {{"track", drums}, {"parent", 0}, {"index", 0}});
	CHECK(f.visibility().at("configurations") ==
		Json{{{"name", "One"}, {"hidden", Json{folder}}}, {{"name", "Two"}, {"hidden", Json{folder}}}});
}

// #1694: Add Configuration sends the active one, unmodified, while it makes the new one active: the active one keeps
// its own form, so a track it hid only with its folder, though hidden holds it on its own, leaves it with the folder,
// and it shows as modified again then. Update Configuration takes the form of hidden.
TEST_CASE("adding a configuration leaves the active one's tracks as they were", "[unit]")
{
	Fixture f;
	const uint64_t folder = f.call("track.add", {{"type", "folder"}}).at("track").at("id").get<uint64_t>();
	const uint64_t drums =
		f.call("track.add", {{"type", "audio"}, {"parent", folder}, {"index", 0}}).at("track").at("id").get<uint64_t>();
	const Json both = sorted({folder, drums});
	f.call("trackVisibility.set", {{"hidden", {drums}}});
	f.call("trackVisibility.set", {{"hidden", both}});
	f.call("trackVisibility.set",
		{{"configurations", {{{"name", "Band"}, {"hidden", {folder}}}}}, {"configuration", "Band"}, {"hidden", both}});
	REQUIRE(f.visibility().at("modified") == false);

	// Add Configuration, as the UI sends it.
	f.call("trackVisibility.set",
		{{"configurations", {{{"name", "Band"}, {"hidden", both}}, {{"name", "Mix"}, {"hidden", both}}}},
			{"configuration", "Mix"}, {"hidden", both}});
	f.call("track.move", {{"track", drums}, {"parent", 0}, {"index", 0}});
	CHECK(f.hidden() == both);
	CHECK(f.visibility().at("configurations") ==
		Json{{{"name", "Band"}, {"hidden", Json{folder}}}, {{"name", "Mix"}, {"hidden", both}}});
	CHECK(f.visibility().at("modified") == false);
	CHECK(f.call("trackVisibility.set", {{"configuration", "Band"}}).at("hidden") == Json{folder});
}

// #1622, #1694: a file saved before #1533 holds the tracks inside hidden folders in hidden and the configurations as
// tracks hidden on their own, and they load that way: such a track stays hidden when it leaves the folder, until the
// folder is shown and hidden again.
TEST_CASE("a track inside a hidden folder from a file from before stays hidden when it leaves the folder", "[unit]")
{
	Fixture f;
	const uint64_t folder = f.call("track.add", {{"type", "folder"}}).at("track").at("id").get<uint64_t>();
	const uint64_t guitar =
		f.call("track.add", {{"type", "audio"}, {"parent", folder}, {"index", 0}}).at("track").at("id").get<uint64_t>();
	const test::TempDir dir;
	const std::string file = (dir.path() / "before.dawproject").u8string();
	f.call("project.save", {{"path", file}});
	std::map<std::string, std::string> entries = test::readZip(file);
	Json extension = Json::parse(entries.at("gnubase.json"));
	const Json both = sorted({folder, guitar});
	extension.at("project")["trackVisibility"] = {{"hidden", both}, {"sync", ""},
		{"configurations", {{{"name", "Band"}, {"hidden", both}}}}, {"configuration", "Band"}};
	entries["gnubase.json"] = extension.dump();
	test::writeZip(file, entries);

	f.call("project.load", {{"path", file}});
	const auto moveGuitar = [&](uint64_t parent)
	{ f.call("track.move", {{"track", guitar}, {"parent", parent}, {"index", 0}}); };
	moveGuitar(0);
	CHECK(f.hidden() == both);
	CHECK(f.visibility().at("configurations").at(0).at("hidden") == both);
	CHECK(f.visibility().at("modified") == false);

	moveGuitar(folder);
	f.call("trackVisibility.set", {{"hidden", Json::array()}});
	f.call("trackVisibility.set", {{"hidden", {folder}}});
	moveGuitar(0);
	CHECK(f.hidden() == Json{folder});
}

// #1258: a set that gives the visibility the project has changes nothing: no event, no revision, no history.
TEST_CASE("trackVisibility.set with the visibility the project has changes nothing", "[unit]")
{
	Fixture f;
	std::mutex mutex;
	int visibilityChanges = 0;
	int mixerChanges = 0;
	const engine::Listener listener(f.engine,
		[&](const engine::Event& event)
		{
			const std::scoped_lock lock(mutex);
			if (event.name == "trackVisibility.changed")
				++visibilityChanges;
			if (event.name == "mixer.changed")
				++mixerChanges;
		});
	const uint64_t a = f.track("audio").first;
	const uint64_t b = f.track("audio").first;
	const Json set = {{"hidden", {b, a, b}}, {"sync", "window1"}};
	const Json result = f.call("trackVisibility.set", set);
	const auto revision = [&f] { return f.call("project.revision").at("revision").get<uint64_t>(); };
	const uint64_t first = revision();
	const Json history = f.call("history.get");
	int visibilityCount = 0;
	int mixerCount = 0;
	{
		const std::scoped_lock lock(mutex);
		visibilityCount = visibilityChanges;
		mixerCount = mixerChanges;
	}

	// The same set, its parts and an empty set return the visibility and change nothing.
	CHECK(f.call("trackVisibility.set", set) == result);
	CHECK(f.call("trackVisibility.set", {{"hidden", sorted({a, b})}}) == result);
	CHECK(f.call("trackVisibility.set", {{"sync", "window1"}}) == result);
	CHECK(f.call("trackVisibility.set", Json::object()) == result);
	CHECK(revision() == first);
	CHECK(f.call("history.get").at("position") == history.at("position"));
	{
		const std::scoped_lock lock(mutex);
		CHECK(visibilityChanges == visibilityCount);
		CHECK(mixerChanges == mixerCount);
	}

	// A change still advances the revision and announces it.
	f.call("trackVisibility.set", {{"hidden", {a}}});
	CHECK(revision() == first + 1);
	{
		const std::scoped_lock lock(mutex);
		CHECK(visibilityChanges == visibilityCount + 1);
	}
}

// The track type filter (Set Track Type Filter, reference manual pp. 58, 67-68): the track types the track list
// hides. A filter of its own, which no configuration holds, which the mixers that follow the tracks don't take and
// which isn't a project undo step; a track type it doesn't know is refused.
TEST_CASE("the track type filter hides the track types it names, saved with the project", "[unit]")
{
	Fixture f;
	f.track("audio");
	f.track("midi");
	f.track("marker");
	CHECK(f.visibility().at("hiddenTypes").empty());

	f.call("trackVisibility.set", {{"hiddenTypes", {"midi", "marker", "midi"}}});
	CHECK(f.visibility().at("hiddenTypes") == sortedTypes({"marker", "midi"}));
	// Only the track list hides them: the tracks aren't hidden, and the mixers that follow keep their channels.
	CHECK(f.hidden().empty());
	CHECK(f.mixerHidden("lower").empty());
	CHECK(!f.visibility().at("modified").get<bool>());
	CHECK_THAT(f.fails("trackVisibility.set", {{"hiddenTypes", {"bogus"}}}), ContainsSubstring("track type"));
	CHECK(f.visibility().at("hiddenTypes") == sortedTypes({"marker", "midi"}));

	// Not an undo step: undo takes back the last track, and the filter stays.
	f.call("history.undo");
	CHECK(f.call("project.get").at("tracks").size() == 2);
	CHECK(f.visibility().at("hiddenTypes") == sortedTypes({"marker", "midi"}));

	// Saved with the project, and loaded again.
	const test::TempDir dir;
	const std::string file = (dir.path() / "type-filter.dawproject").u8string();
	f.call("project.save", {{"path", file}});
	f.call("project.new");
	CHECK(f.visibility().at("hiddenTypes").empty());
	f.call("project.load", {{"path", file}});
	// The filter names types, not tracks: the marker track went with the undo, and its type stays in it.
	CHECK(f.visibility().at("hiddenTypes") == sortedTypes({"marker", "midi"}));

	// A type the build doesn't know, and one twice, don't come in from a file.
	std::map<std::string, std::string> entries = test::readZip(file);
	Json extension = Json::parse(entries.at("gnubase.json"));
	extension.at("project").at("trackVisibility")["hiddenTypes"] = {"bogus", "midi", "audio", "audio"};
	entries["gnubase.json"] = extension.dump();
	test::writeZip(file, entries);
	f.call("project.load", {{"path", file}});
	CHECK(f.visibility().at("hiddenTypes") == sortedTypes({"audio", "midi"}));
	CHECK(f.hidden().empty());
	CHECK(f.mixerHidden("lower").empty());

	// The whole filter gone again shows every type.
	f.call("trackVisibility.set", {{"hiddenTypes", Json::array()}});
	CHECK(f.visibility().at("hiddenTypes").empty());
	CHECK(f.call("project.get").at("tracks").size() == 2);
}

// Undo and Redo Visibility Change of the tracks (reference manual pp. 456-457): up to 10 visibility changes go back
// and forward again, only what the track list shows, and a new change drops what was undone.
TEST_CASE("Undo and Redo Visibility Change take the track list back and forward", "[unit]")
{
	Fixture f;
	const auto [a, aChannel] = f.track("audio");
	const auto [b, bChannel] = f.track("instrument");
	f.track("marker"); // the project undo step below takes it back
	const auto revision = [&f] { return f.call("project.revision").at("revision").get<uint64_t>(); };

	// Nothing to undo or redo: no event, and the project doesn't count as modified.
	const uint64_t start = revision();
	CHECK(f.call("trackVisibility.undoVisibility").at("hidden").empty());
	CHECK(f.call("trackVisibility.redoVisibility").at("hidden").empty());
	CHECK(revision() == start);

	// Two changes: hiding a track, then b with the track type filter.
	f.call("trackVisibility.set", {{"hidden", {a}}});
	f.call("trackVisibility.set", {{"hidden", {a, b}}, {"hiddenTypes", {"midi"}}});
	CHECK(f.mixerHidden("lower") == Json{aChannel, bChannel});

	// Undo takes back both, and the mixers that follow show the channels again.
	Json visibility = f.call("trackVisibility.undoVisibility");
	CHECK(visibility.at("hidden") == Json{a});
	CHECK(visibility.at("hiddenTypes").empty());
	CHECK(f.mixerHidden("lower") == Json{aChannel});
	// Redo does them again.
	visibility = f.call("trackVisibility.redoVisibility");
	CHECK(visibility.at("hidden") == Json{a, b});
	CHECK(visibility.at("hiddenTypes") == Json{"midi"});
	CHECK(f.mixerHidden("lower") == Json{aChannel, bChannel});
	// Not a project undo step: undo takes back the last track instead, and the visibility stays.
	f.call("history.undo");
	CHECK(f.call("project.get").at("tracks").size() == 2);
	CHECK(f.hidden() == Json{a, b});

	// A new change drops what was undone.
	f.call("trackVisibility.undoVisibility");
	f.call("trackVisibility.set", {{"hidden", {b}}});
	CHECK(f.call("trackVisibility.redoVisibility").at("hidden") == Json{b});

	// Only what the track list shows goes back: the configurations and the sync stay.
	f.call("trackVisibility.set", {{"configurations", {{{"name", "Mix"}, {"hidden", {a}}}}}, {"sync", "window1"}});
	const std::string settings = f.visibility().at("configurations").dump();
	f.call("trackVisibility.undoVisibility");
	CHECK(f.visibility().at("configurations").dump() == settings);
	CHECK(f.visibility().at("sync") == "window1");
	// The change before the configurations set hid b, so a goes back.
	CHECK(f.visibility().at("hidden") == Json{a});

	// Up to 10 changes go back; an 11th changes nothing.
	f.call("project.new");
	const uint64_t c = f.track("audio").first;
	const uint64_t d = f.track("audio").first;
	for (int step = 0; step < 12; ++step)
		f.call("trackVisibility.set", {{"hidden", {step % 2 == 0 ? c : d}}});
	int undone = 0;
	for (int step = 0; step < 11; ++step)
	{
		const uint64_t was = revision();
		f.call("trackVisibility.undoVisibility");
		if (revision() != was)
			++undone;
	}
	CHECK(undone == 10);
}

// Show Tracks with Data (reference manual pp. 67-68): the track visibility agent that shows the tracks with events,
// parts, video events or markers in a range, the folders around them, and hides the other tracks. Each is a visibility
// change.
TEST_CASE(
	"the tracks with data agent shows the tracks with events, parts, video events or markers and hides the others",
	"[unit]")
{
	Fixture f;
	constexpr int64_t bar = 4 * int64_t{1720320}; // ticks
	const uint64_t early = f.track("midi").first;
	const uint64_t late = f.track("midi").first;
	const uint64_t empty = f.track("audio").first;
	const uint64_t earlyAudio = f.track("audio").first;
	const uint64_t lateAudio = f.track("audio").first;
	const uint64_t marker = f.track("marker").first;
	const Json band = f.call("track.add", {{"type", "folder"}, {"name", "Band"}});
	const uint64_t folder = band.at("track").at("id").get<uint64_t>();
	const uint64_t inside = f.track("audio").first;
	f.call("track.move", {{"track", inside}, {"parent", folder}, {"index", 0}});
	f.call("midiPart.add", {{"track", early}, {"position", 0}, {"length", bar}});
	f.call("midiPart.add", {{"track", late}, {"position", 100 * bar}, {"length", bar}});
	// Audio counts as an event (a second of a clip) and as a part, empty or not.
	const Json media =
		f.call("media.add", {{"path", "take.wav"}, {"sampleRate", 48000}, {"channels", 1}, {"length", 48000}});
	const Json clip = f.call("clip.add", {{"media", media.at("media").at("id")}}).at("clip").at("id");
	f.call("audioEvent.add", {{"track", earlyAudio}, {"clip", clip}, {"position", 0}, {"length", 48000}});
	f.call("audioPart.add", {{"track", lateAudio}, {"position", 100 * bar}, {"length", bar}});
	f.call("audioPart.add", {{"track", inside}, {"position", 0}, {"length", bar}});
	// A video event counts like an event (a film of 4 s from the project's start), and a marker like one.
	const test::TempDir films;
	const auto movie = films.path() / "clip.avi";
	test::writeBytes(movie, test::makeAvi(320, 240, 1, 25, 100)); // 4 s at 25 fps
	const Json film = f.call("media.add", {{"path", movie.u8string()}}).at("media").at("id");
	const uint64_t video = f.track("video").first;
	f.call("videoEvent.add", {{"media", film}, {"track", video}, {"position", 0}});
	f.call("marker.add", {{"type", "cycle"}, {"track", marker}, {"position", 0}, {"end", bar}});
	// A position marker has the same position and end: it counts as one sample long, so its track shows when the
	// cursor sits exactly on it, where a jump to a marker leaves it, and when a locator does.
	const auto rate = f.call("project.get").at("sampleRate").get<double>();
	const int64_t left = static_cast<int64_t>(rate * 50);
	const auto pointMarker = [&f](int64_t position)
	{
		const uint64_t track =
			f.call("track.add", {{"type", "marker"}, {"timeBase", "linear"}}).at("track").at("id").get<uint64_t>();
		f.call("marker.add", {{"type", "position"}, {"track", track}, {"position", position}});
		return track;
	};
	const uint64_t onCursor = pointMarker(0);
	const uint64_t onLocator = pointMarker(left);
	const auto hides = [](const Json& hidden, uint64_t track)
	{ return std::find(hidden.begin(), hidden.end(), Json(track)) != hidden.end(); };

	// With data anywhere: the tracks with events, parts, video events or markers and the folder around one of them; the
	// empty track and the folder without data hide.
	Json hidden = f.call("trackVisibility.showTracksWithData").at("hidden");
	CHECK(!hides(hidden, early));
	CHECK(!hides(hidden, late));
	CHECK(!hides(hidden, earlyAudio));
	CHECK(!hides(hidden, lateAudio));
	CHECK(!hides(hidden, video));
	CHECK(!hides(hidden, marker));
	CHECK(!hides(hidden, inside));
	CHECK(!hides(hidden, folder));
	CHECK(hides(hidden, empty));
	// The track list and the event display leave them out, and the mixers that follow hide their channels.
	CHECK(f.hidden() == hidden);

	// At the cursor, at the project's start: the early part, the event, the film and the marker only.
	f.call("transport.locate", {{"position", 0}});
	hidden = f.call("trackVisibility.showTracksWithData", {{"range", "cursor"}}).at("hidden");
	CHECK(!hides(hidden, early));
	CHECK(hides(hidden, late));
	CHECK(!hides(hidden, earlyAudio));
	CHECK(hides(hidden, lateAudio));
	CHECK(!hides(hidden, video));
	CHECK(!hides(hidden, marker));
	CHECK(!hides(hidden, onCursor));

	// Between the locators, well after the first bar and around bar 101 at any common tempo: the late part only.
	f.call("transport.set", {{"left", left}, {"right", static_cast<int64_t>(rate * 1000)}});
	hidden = f.call("trackVisibility.showTracksWithData", {{"range", "locators"}}).at("hidden");
	CHECK(hides(hidden, early));
	CHECK(!hides(hidden, late));
	CHECK(hides(hidden, earlyAudio));
	CHECK(!hides(hidden, lateAudio));
	CHECK(hides(hidden, video));
	CHECK(hides(hidden, marker));
	CHECK(!hides(hidden, onLocator));

	// Each is a visibility change: Undo Visibility Change goes back to the cursor's range, then to every track.
	hidden = f.call("trackVisibility.undoVisibility").at("hidden");
	CHECK(!hides(hidden, early));
	CHECK(hides(hidden, late));
	hidden = f.call("trackVisibility.undoVisibility").at("hidden");
	CHECK(!hides(hidden, early));
	CHECK(!hides(hidden, late));
	CHECK(hides(hidden, empty));
	CHECK(f.call("trackVisibility.undoVisibility").at("hidden").empty());
}

// The position of a configuration in the list (reference manual pp. 455-457): Move Configuration to Position changes
// it, and the key commands for the first eight configurations apply the configuration at their position.
TEST_CASE("a configuration is applied by its position in the list", "[unit]")
{
	Fixture f;
	const uint64_t a = f.track("audio").first;
	const uint64_t b = f.track("midi").first;
	f.call("trackVisibility.set",
		{{"configurations", {{{"name", "One"}, {"hidden", {a}}}, {{"name", "Two"}, {"hidden", {b}}}}}});
	CHECK(f.visibility().at("configuration") == "");

	// The configuration at a position becomes active and hides its tracks.
	Json visibility = f.call("trackVisibility.set", {{"configurationPosition", 2}});
	CHECK(visibility.at("configuration") == "Two");
	CHECK(visibility.at("hidden") == Json{b});
	// One beyond the list is refused, and the visibility stays.
	CHECK_THAT(f.fails("trackVisibility.set", {{"configurationPosition", 3}}), ContainsSubstring("position"));
	CHECK(f.visibility().at("configuration") == "Two");

	// Move Configuration to Position puts another one at position 1, which the key commands apply.
	f.call("trackVisibility.set",
		{{"configurations", {{{"name", "Two"}, {"hidden", {b}}}, {{"name", "One"}, {"hidden", {a}}}}}});
	CHECK(f.visibility().at("configuration") == "Two");
	CHECK(f.call("trackVisibility.set", {{"configurationPosition", 1}}).at("hidden") == Json{b});
	visibility = f.call("trackVisibility.set", {{"configurationPosition", 2}});
	CHECK(visibility.at("configuration") == "One");
	CHECK(visibility.at("hidden") == Json{a});
}
