// SPDX-License-Identifier: GPL-3.0-or-later
// What the MIDI editors show (#126, docs/features/midi-editors.md): editor.get, editor.open, editor.set and
// editor.close. tests/midieditor_tests.cpp drives the editors in the app.
#include "engine/engine.h"

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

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

		uint64_t track(const std::string& type, uint64_t parent = 0)
		{
			Json parameters = {{"type", type}};
			if (parent != 0)
				parameters["parent"] = parent;
			return call("track.add", parameters).at("track").at("id").get<uint64_t>();
		}

		uint64_t part(uint64_t track, int64_t position)
		{
			return call("midiPart.add", {{"track", track}, {"position", position}, {"length", 1920}})
				.at("part")
				.at("id")
				.get<uint64_t>();
		}

		Json view(const std::string& editor) { return call("editor.get", {{"editor", editor}}); }

		engine::Engine engine;
		engine::Client client{engine};
	};

	std::vector<uint64_t> ids(const Json& json)
	{
		return json.get<std::vector<uint64_t>>();
	}
}

TEST_CASE("a MIDI editor opens with several parts on several tracks, in the track list's order", "[unit]")
{
	Fixture f;
	std::mutex mutex;
	std::vector<Json> changes;
	const engine::Listener listener(f.engine,
		[&](const engine::Event& event)
		{
			const std::scoped_lock lock(mutex);
			if (event.name == "editor.changed")
				changes.push_back(event.data);
		});
	const Json closed = {{"editor", "window"}, {"open", false}, {"parts", Json::array()}, {"activePart", 0},
		{"activeTrack", 0}, {"editable", Json::array()}, {"editingMode", "allParts"}, {"keepContents", false},
		{"globalTracks", Json::array()}};
	// The key editor's settings (tests/keyeditor_tests.cpp) and the list editor's (tests/listeditor_tests.cpp) aside.
	Json shown = f.view("window");
	for (const char* key : {"selection", "range", "stepInput", "midiInput", "stepPosition", "moveInsert", "recordPitch",
			 "recordVelocity", "recordReleaseVelocity", "keepNotes", "insertVelocity", "lengthQuantize", "content",
			 "lanes", "showLanes", "soundSlotsLane", "collapsedGroups", "autoSelectControllers", "controllerSelection",
			 "eventSelection", "pitchVisibility", "reverseSounds", "visibleSounds", "soundsInUse", "soundNames",
			 "soloInstrument", "soloEditor", "soloEditorMode", "trackLoop", "trackLoopStart", "trackLoopEnd",
			 "showNoteLength", "gridType", "showExpression", "expressionDoubleClick", "expressionType",
			 "noteExpressions", "acousticFeedback", "snap", "eventColors", "indicateTranspositions", "transpositions",
			 "showFilters", "showValueDisplay", "showStatusLine", "timeFormat", "lanesHeight", "showPartBorders"})
		shown.erase(key);
	CHECK(shown == closed);

	const uint64_t keys = f.track("midi");
	const uint64_t synth = f.track("instrument");
	const uint64_t keysLater = f.part(keys, 3840);
	const uint64_t keysFirst = f.part(keys, 0);
	const uint64_t synthPart = f.part(synth, 0);

	// The parts as the Activate Part for Editing menu lists them (p. 1143): by track, then by position.
	const Json opened = f.call("editor.open", {{"editor", "window"}, {"parts", {synthPart, keysLater, keysFirst}}});
	CHECK(opened.at("open") == true);
	CHECK(ids(opened.at("parts")) == std::vector<uint64_t>{keysFirst, keysLater, synthPart});
	CHECK(opened.at("activePart") == keysFirst);
	CHECK(opened.at("activeTrack") == keys);
	CHECK(ids(opened.at("editable")) == std::vector<uint64_t>{keysFirst, keysLater, synthPart});
	CHECK(f.view("window") == opened);
	CHECK(f.view("lower").at("open") == false); // each editor has its own
	{
		const std::scoped_lock lock(mutex);
		REQUIRE(changes.size() == 1);
		CHECK(changes.back() == opened);
	}

	CHECK(f.call("editor.open", {{"editor", "lower"}, {"parts", {synthPart, keysFirst}}, {"activePart", synthPart}})
			  .at("activeTrack") == synth);
	CHECK_THAT(f.fails("editor.open", {{"editor", "lower"}, {"parts", {keysFirst}}, {"activePart", synthPart}}),
		ContainsSubstring("isn't one of the parts"));
	CHECK_THAT(f.fails("editor.open", {{"editor", "lower"}, {"parts", {keys}}}), ContainsSubstring("no MIDI part"));
	CHECK_THAT(f.fails("editor.open", {{"editor", "lower"}, {"parts", Json::array()}}), ContainsSubstring("parts"));
	CHECK_THAT(f.fails("editor.open", {{"editor", "other"}, {"parts", {keysFirst}}}), ContainsSubstring("editor"));

	// Editors aren't in the project: no undo step, and the project doesn't change.
	const Json revision = f.call("project.revision");
	const Json history = f.call("history.get");
	f.call("editor.set", {{"editor", "window"}, {"activePart", synthPart}, {"editingMode", "activePart"}});
	f.call("editor.close", {{"editor", "lower"}});
	CHECK(f.call("project.revision") == revision);
	CHECK(f.call("history.get") == history);

	// Closing it lets go of the parts and of Keep Editor Contents (p. 1153); the editing mode stays.
	f.call("editor.set", {{"editor", "window"}, {"keepContents", true}, {"editingMode", "activeTrack"}});
	const Json closedAgain = f.call("editor.close", {{"editor", "window"}});
	CHECK(closedAgain.at("open") == false);
	CHECK(closedAgain.at("parts").empty());
	CHECK(closedAgain.at("keepContents") == false);
	CHECK(closedAgain.at("editingMode") == "activeTrack");
	CHECK_THAT(
		f.fails("editor.set", {{"editor", "window"}, {"activePart", keysFirst}}), ContainsSubstring("isn't open"));
}

TEST_CASE("the active part and the part editing mode decide which parts an editor edits", "[unit]")
{
	Fixture f;
	const uint64_t keys = f.track("midi");
	const uint64_t bass = f.track("midi");
	const uint64_t keys1 = f.part(keys, 0);
	const uint64_t keys2 = f.part(keys, 1920);
	const uint64_t bass1 = f.part(bass, 0);
	f.call("editor.open", {{"editor", "lower"}, {"parts", {keys1, keys2, bass1}}});

	// Part Editing Mode (pp. 1142-1143): all parts, the active part, all parts on the active track.
	Json view = f.call("editor.set", {{"editor", "lower"}, {"activePart", keys2}, {"editingMode", "activePart"}});
	CHECK(ids(view.at("editable")) == std::vector<uint64_t>{keys2});
	view = f.call("editor.set", {{"editor", "lower"}, {"editingMode", "activeTrack"}});
	CHECK(ids(view.at("editable")) == std::vector<uint64_t>{keys1, keys2});
	view = f.call("editor.set", {{"editor", "lower"}, {"activeTrack", bass}});
	CHECK(view.at("activePart") == bass1);
	CHECK(ids(view.at("editable")) == std::vector<uint64_t>{bass1});
	CHECK_THAT(f.fails("editor.set", {{"editor", "lower"}, {"editingMode", "some"}}), ContainsSubstring("editingMode"));
	CHECK_THAT(f.fails("editor.set", {{"editor", "lower"}, {"activePart", 999}}), ContainsSubstring("doesn't show"));

	// A part removed leaves the editor; the active part moves to the first one left.
	f.call("event.remove", {{"events", {bass1}}});
	view = f.view("lower");
	CHECK(ids(view.at("parts")) == std::vector<uint64_t>{keys1, keys2});
	CHECK(view.at("activePart") == keys1);
	f.call("history.undo");
	CHECK(ids(f.view("lower").at("parts")) == std::vector<uint64_t>{keys1, keys2, bass1});
}

TEST_CASE("the Visibility tab shows and hides tracks' parts in an editor", "[unit]")
{
	Fixture f;
	const uint64_t folder = f.track("folder");
	const uint64_t keys = f.track("midi", folder);
	const uint64_t synth = f.track("instrument", folder);
	const uint64_t bass = f.track("midi");
	const uint64_t empty = f.track("midi");
	const uint64_t keys1 = f.part(keys, 0);
	const uint64_t keys2 = f.part(keys, 1920);
	const uint64_t synth1 = f.part(synth, 0);
	const uint64_t bass1 = f.part(bass, 0);
	f.call("editor.open", {{"editor", "window"}, {"parts", {keys1}}});

	// Showing a track shows all its parts and activates it (p. 1151).
	Json view = f.call("editor.set", {{"editor", "window"}, {"showTracks", {bass}}});
	CHECK(ids(view.at("parts")) == std::vector<uint64_t>{keys1, bass1});
	CHECK(view.at("activeTrack") == bass);
	view = f.call("editor.set", {{"editor", "window"}, {"showTracks", {keys}}});
	CHECK(ids(view.at("parts")) == std::vector<uint64_t>{keys1, keys2, bass1});
	CHECK(view.at("activePart") == keys1);
	view = f.call("editor.set", {{"editor", "window"}, {"hideTracks", {keys}}});
	CHECK(ids(view.at("parts")) == std::vector<uint64_t>{bass1});
	// A folder shows the tracks inside; exclusively hides the others.
	view = f.call("editor.set", {{"editor", "window"}, {"showTracks", {folder}}, {"exclusive", true}});
	CHECK(ids(view.at("parts")) == std::vector<uint64_t>{keys1, keys2, synth1});
	// At least one track stays shown; tracks without parts can't show.
	CHECK_THAT(f.fails("editor.set", {{"editor", "window"}, {"hideTracks", {folder}}}),
		ContainsSubstring("at least one track"));
	CHECK_THAT(
		f.fails("editor.set", {{"editor", "window"}, {"showTracks", {empty}}}), ContainsSubstring("has no MIDI parts"));
	CHECK(ids(f.view("window").at("parts")) == std::vector<uint64_t>{keys1, keys2, synth1}); // nothing changed
}

TEST_CASE("tracks hidden in the project window or holding locked parts can't show in an editor", "[unit]")
{
	// Reference manual p. 1151 (#625).
	Fixture f;
	const uint64_t folder = f.track("folder");
	const uint64_t keys = f.track("midi", folder);
	const uint64_t pads = f.track("midi", folder);
	const uint64_t bass = f.track("midi");
	const uint64_t keys1 = f.part(keys, 0);
	const uint64_t pads1 = f.part(pads, 0);
	const uint64_t bass1 = f.part(bass, 0);
	f.call("editor.open", {{"editor", "window"}, {"parts", {bass1}}});

	f.call("trackVisibility.set", {{"hidden", {pads}}});
	CHECK_THAT(f.fails("editor.set", {{"editor", "window"}, {"showTracks", {pads}}}),
		ContainsSubstring("hidden in the project window"));
	// A folder shows the tracks inside it that aren't hidden.
	Json view = f.call("editor.set", {{"editor", "window"}, {"showTracks", {folder}}});
	CHECK(ids(view.at("parts")) == std::vector<uint64_t>{keys1, bass1});
	// Hiding a track that can't show still works.
	view = f.call("editor.set", {{"editor", "window"}, {"hideTracks", {keys, pads}}});
	CHECK(ids(view.at("parts")) == std::vector<uint64_t>{bass1});
	// A folder whose tracks are all hidden has nothing to show.
	f.call("trackVisibility.set", {{"hidden", {keys, pads}}});
	CHECK_THAT(f.fails("editor.set", {{"editor", "window"}, {"showTracks", {folder}}}),
		ContainsSubstring("has no parts that can show"));

	f.call("trackVisibility.set", {{"hidden", Json::array()}});
	f.call("event.set", {{"events", {keys1}}, {"lock", true}});
	CHECK_THAT(f.fails("editor.set", {{"editor", "window"}, {"showTracks", {keys}}}), ContainsSubstring("locked"));
	CHECK_THAT(f.fails("editor.set", {{"editor", "window"}, {"showTracks", {folder}}}), ContainsSubstring("locked"));
	CHECK(ids(f.view("window").at("parts")) == std::vector<uint64_t>{bass1}); // nothing changed
	view = f.call("editor.set", {{"editor", "window"}, {"showTracks", {pads}}});
	CHECK(ids(view.at("parts")) == std::vector<uint64_t>{pads1, bass1});

	// A locked track (#2929) neither, nor a folder that holds one.
	f.call("event.set", {{"events", {keys1}}, {"lock", false}});
	f.call("editor.set", {{"editor", "window"}, {"hideTracks", {pads}}});
	f.call("track.set", {{"track", keys}, {"lock", true}});
	for (const uint64_t track : {keys, folder})
		CHECK_THAT(f.fails("editor.set", {{"editor", "window"}, {"showTracks", {track}}}), ContainsSubstring("locked"));
	CHECK(ids(f.view("window").at("parts")) == std::vector<uint64_t>{bass1});
	// The Lock of a group or effect track, which has no events, keeps nothing from showing.
	f.call("track.set", {{"track", keys}, {"lock", false}});
	for (const char* type : {"group", "effect"})
		f.call("track.set", {{"track", f.track(type, folder)}, {"lock", true}});
	view = f.call("editor.set", {{"editor", "window"}, {"showTracks", {folder}}});
	CHECK(ids(view.at("parts")) == std::vector<uint64_t>{keys1, pads1, bass1});
}

TEST_CASE("an editor whose parts are all removed still takes settings that don't change its parts", "[unit]")
{
	Fixture f;
	const uint64_t keys = f.track("midi");
	const uint64_t part = f.part(keys, 0);
	f.call("editor.open", {{"editor", "lower"}, {"parts", {part}}});
	f.call("editor.set", {{"editor", "lower"}, {"keepContents", true}});
	f.call("track.remove", {{"track", keys}});
	REQUIRE(f.view("lower").at("parts").empty());

	Json view = f.call("editor.set", {{"editor", "lower"}, {"keepContents", false}});
	CHECK(view.at("keepContents") == false);
	view = f.call("editor.set", {{"editor", "lower"}, {"editingMode", "allParts"}});
	CHECK(view.at("editingMode") == "allParts");
	// Changing the parts still needs one to stay shown.
	CHECK_THAT(f.fails("editor.set", {{"editor", "lower"}, {"parts", Json::array()}}),
		ContainsSubstring("at least one track"));
}

TEST_CASE("the list editor's window shows the list editor, beside the editor window", "[unit]")
{
	Fixture f;
	const uint64_t keys = f.track("midi");
	const uint64_t synth = f.track("instrument");
	const uint64_t keysPart = f.part(keys, 0);
	const uint64_t synthPart = f.part(synth, 0);

	// Closed, it shows the list editor too: it is that editor's window (pp. 1243-1258).
	Json view = f.view("listWindow");
	CHECK(view.at("open") == false);
	CHECK(view.at("content") == "list");

	view = f.call("editor.open", {{"editor", "listWindow"}, {"parts", {keysPart}}});
	CHECK(view.at("open") == true);
	CHECK(view.at("content") == "list");
	CHECK(view.at("editor") == "listWindow");
	// The editor window is another editor's: it stays closed, and the key editor opens beside this one.
	CHECK(f.view("window").at("open") == false);
	f.call("editor.set", {{"editor", "window"}, {"content", "key"}});
	f.call("editor.open", {{"editor", "window"}, {"parts", {synthPart}}});
	CHECK(f.view("window").at("content") == "key");
	CHECK(ids(f.view("window").at("parts")) == std::vector<uint64_t>{synthPart});
	CHECK(ids(f.view("listWindow").at("parts")) == std::vector<uint64_t>{keysPart});

	// It shows the list editor only (p. 1243), also when opening it.
	f.call("editor.open", {{"editor", "listWindow"}, {"parts", {synthPart}}});
	CHECK(f.view("listWindow").at("content") == "list");
	CHECK_THAT(f.fails("editor.open", {{"editor", "listWindow"}, {"parts", {keysPart}}, {"content", "key"}}),
		ContainsSubstring("shows the list editor"));
	CHECK_THAT(f.fails("editor.set", {{"editor", "listWindow"}, {"content", "drum"}}),
		ContainsSubstring("shows the list editor"));
	// It keeps what it has when it refuses.
	CHECK(ids(f.view("listWindow").at("parts")) == std::vector<uint64_t>{synthPart});

	// Closing it leaves the editor window as it is, and the list editor's settings stay.
	f.call("editor.set", {{"editor", "listWindow"}, {"showStatusLine", true}, {"timeFormat", "samples"}});
	const Json closedView = f.call("editor.close", {{"editor", "listWindow"}});
	CHECK(closedView.at("open") == false);
	CHECK(closedView.at("parts").empty());
	CHECK(closedView.at("content") == "list");
	CHECK(closedView.at("timeFormat") == "samples");
	CHECK(f.view("window").at("open") == true);
	CHECK(ids(f.view("window").at("parts")) == std::vector<uint64_t>{synthPart});

	// A new project closes it, as it closes the other editors.
	f.call("project.new");
	CHECK(f.view("listWindow").at("open") == false);
	CHECK(f.view("listWindow").at("content") == "list");
}

TEST_CASE("the editor window shows global tracks, and a new project closes the editors", "[unit]")
{
	Fixture f;
	const uint64_t keys = f.track("midi");
	const uint64_t ruler = f.track("ruler");
	const uint64_t markers = f.call("marker.add", Json::object()).at("marker").at("track").get<uint64_t>();
	const uint64_t part = f.part(keys, 0);
	f.call("editor.open", {{"editor", "window"}, {"parts", {part}}});

	// In the track list's order (p. 1145); the marker track came last, so it's below the ruler track.
	Json view = f.call("editor.set", {{"editor", "window"}, {"globalTracks", {markers, ruler}}});
	CHECK(ids(view.at("globalTracks")) == std::vector<uint64_t>{ruler, markers});
	CHECK_THAT(f.fails("editor.set", {{"editor", "window"}, {"globalTracks", {keys}}}),
		ContainsSubstring("isn't a global track"));
	// The lower zone's editor has no global tracks (p. 1146).
	CHECK_THAT(f.fails("editor.set", {{"editor", "lower"}, {"globalTracks", {ruler}}}),
		ContainsSubstring("only the editor window"));
	f.call("track.remove", {{"track", ruler}});
	CHECK(ids(f.view("window").at("globalTracks")) == std::vector<uint64_t>{markers});
	// The tempo and signature tracks are global tracks too (#729).
	const uint64_t tempo = f.track("tempo");
	const uint64_t signature = f.track("signature");
	view = f.call("editor.set", {{"editor", "window"}, {"globalTracks", {tempo, signature}}});
	CHECK(ids(view.at("globalTracks")) == std::vector<uint64_t>{tempo, signature});

	f.call("project.new");
	view = f.view("window");
	CHECK(view.at("open") == false);
	CHECK(view.at("parts").empty());
	CHECK(view.at("globalTracks").empty());
}

TEST_CASE("the editors announce parts that a change removes and a new project closing them", "[unit]")
{
	Fixture f;
	const uint64_t keys = f.track("midi");
	const uint64_t bass = f.track("midi");
	const uint64_t keys1 = f.part(keys, 0);
	const uint64_t bass1 = f.part(bass, 0);
	const uint64_t lead = f.track("midi");
	const uint64_t lead1 = f.part(lead, 0);
	f.call("editor.open", {{"editor", "lower"}, {"parts", {keys1, bass1}}, {"activePart", bass1}});
	f.call("editor.open", {{"editor", "window"}, {"parts", {keys1}}});
	std::mutex mutex;
	std::vector<Json> changes;
	const engine::Listener listener(f.engine,
		[&](const engine::Event& event)
		{
			const std::scoped_lock lock(mutex);
			if (event.name == "editor.changed")
				changes.push_back(event.data);
		});
	const auto taken = [&]
	{
		const std::scoped_lock lock(mutex);
		return std::exchange(changes, {});
	};

	// A change that leaves the editors' parts as they are announces nothing for them.
	f.track("midi");
	CHECK(taken().empty());

	// Clients that follow events learn that a removed part left the lower zone's editor, and that undo brought it back.
	f.call("event.remove", {{"events", {bass1}}});
	std::vector<Json> events = taken();
	REQUIRE(events.size() == 1);
	CHECK(events[0] == f.view("lower"));
	CHECK(ids(events[0].at("parts")) == std::vector<uint64_t>{keys1});
	CHECK(events[0].at("activePart") == keys1);
	f.call("history.undo");
	events = taken();
	REQUIRE(events.size() == 1);
	CHECK(ids(events[0].at("parts")) == std::vector<uint64_t>{keys1, bass1});

	// An in-place editor closes with its track, and undo brings it back open with the track's parts.
	const std::string inPlace = "inPlace:" + std::to_string(lead);
	f.call("editor.inPlace", {{"tracks", {lead}}, {"open", true}});
	taken();
	f.call("track.remove", {{"track", lead}});
	events = taken();
	REQUIRE(events.size() == 1);
	CHECK(events[0].at("editor") == inPlace);
	CHECK(events[0].at("open") == false);
	CHECK(events[0].at("parts").empty());
	f.call("history.undo");
	events = taken();
	REQUIRE(events.size() == 1);
	CHECK(events[0] == f.view(inPlace));
	CHECK(events[0].at("open") == true);
	CHECK(ids(events[0].at("parts")) == std::vector<uint64_t>{lead1});
	f.call("editor.inPlace", {{"tracks", {lead}}, {"open", false}});
	taken();

	// A new project closes both editors.
	f.call("project.new");
	events = taken();
	REQUIRE(events.size() == 2);
	CHECK(events[0].at("editor") == "lower");
	CHECK(events[0] == f.view("lower"));
	CHECK(events[1].at("editor") == "window");
	CHECK(events[1].at("open") == false);
	CHECK(events[1].at("parts").empty());
	f.call("project.new");
	CHECK(taken().empty());
}
