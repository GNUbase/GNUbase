// SPDX-License-Identifier: GPL-3.0-or-later
// The track list (#81, docs/features/track-list.md) in the app's project window, driven with ui::Automation as MCP's
// UI tools drive it: every control changes the engine's project, every change from elsewhere shows, and tracks are
// selected, renamed, moved, sized, folded, duplicated, disabled and removed.
#include "testutils/commandholds.h"
#include "testutils/pseudoaudit.h"
#include "testutils/testutils.h"
#include "uiapp.h"

#include "engine/document/serialize.h"
#include "engine/engine.h"
#include "engine/time/tempomap.h"
#include "platform/hosttime.h"
#include "platform/midi/dummyport.h"
#include "ui/automation.h"
#include "ui/enginebinding.h"
#include "ui/eventdisplay.h"
#include "ui/pseudolocale.h"
#include "ui/renderer.h"
#include "ui/rmlui.h"
#include "ui/themes.h"
#include "ui/tracklist.h"

#include <RmlUi/Core/Context.h>
#include <RmlUi/Core/Core.h>
#include <RmlUi/Core/ElementDocument.h>
#include <RmlUi/Core/Elements/ElementFormControlSelect.h>
#include <RmlUi/Core/Property.h>
#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <filesystem>
#include <iterator>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <variant>
#include <vector>

using namespace gnubase;
using Catch::Approx;
using engine::Json;

namespace
{
	constexpr int64_t g_quarter = time::g_ticksPerQuarter;

	Json elements(test::UiApp& app, const std::string& selector)
	{
		return app.ui().dom(std::nullopt, selector, 0).at("elements");
	}

	bool hasClass(const Json& element, const std::string& name)
	{
		const Json classes = element.value("classes", Json::array());
		return std::find(classes.begin(), classes.end(), name) != classes.end();
	}

	std::string row(uint64_t track)
	{
		return "#track-list listitem[value=\"" + std::to_string(track) + "\"]";
	}

	std::string menuItem(const std::string& command)
	{
		return "#track-list-menu > [command=\"" + command + "\"]";
	}

	// The project window with the track list, at a dp ratio of 1.
	struct Tracks
	{
		explicit Tracks(std::vector<std::unique_ptr<midi::Backend>> backends = midi::makeBackends())
			: app({1000, 500}, std::move(backends)), display(app.appUi().showProject()), list(*app.appUi().trackList())
		{
			app.setDpRatio(1.0F);
			app.shell().step(std::chrono::milliseconds(0));
		}

		uint64_t add(const Json& parameters)
		{
			return app.call("track.add", parameters).at("track").at("id").get<uint64_t>();
		}

		// The object with that id in a list of the project.
		Json find(const char* list, const Json& id)
		{
			const Json objects = app.call("project.get").at(list);
			const auto found = std::find_if(
				objects.begin(), objects.end(), [&id](const Json& object) { return object.at("id") == id; });
			REQUIRE(found != objects.end());
			return *found;
		}

		Json track(uint64_t id) { return find("tracks", id); }
		Json channel(uint64_t trackId) { return find("channels", track(trackId).at("channel")); }

		std::vector<uint64_t> order()
		{
			std::vector<uint64_t> ids;
			const Json project = app.call("project.get");
			for (const Json& track : project.at("tracks"))
				ids.push_back(track.at("id").get<uint64_t>());
			return ids;
		}

		// Waits until the list shows that many rows.
		void rows(size_t count, std::chrono::milliseconds timeout = test::g_waitTimeout)
		{
			REQUIRE(app.waitUntil([&] { return elements(app, "#track-list listitem").size() == count; }, timeout));
			app.shell().step(std::chrono::milliseconds(0));
		}

		void click(const std::string& selector, const std::vector<std::string>& modifiers = {}, int count = 1)
		{
			app.ui().click(std::nullopt, {selector, 0, std::nullopt}, ui::MouseButton::Left, count, modifiers);
			app.shell().step(std::chrono::milliseconds(0));
		}

		void chooseOutput(
			const std::string& selector, const std::string& value, const std::vector<std::string>& modifiers = {})
		{
			const Json options = test::selectOptions(app, selector);
			const auto found = std::find_if(
				options.begin(), options.end(), [&](const Json& option) { return option.at("value") == value; });
			REQUIRE(found != options.end());
			const int index = static_cast<int>(std::distance(options.begin(), found));
			click(selector);
			app.screenshot("track-output-choice", {200, 200});
			Rml::Element* option = nullptr;
			Rml::Context& context = app.main().context();
			for (int i = 0; i < context.GetNumDocuments(); ++i)
				if (auto* select =
						dynamic_cast<Rml::ElementFormControlSelect*>(context.GetDocument(i)->QuerySelector(selector)))
					option = select->GetOption(index);
			REQUIRE(option != nullptr);
			const Rml::Vector2f at = option->GetAbsoluteOffset(Rml::BoxArea::Border) +
				(option->GetBox().GetSize(Rml::BoxArea::Border) / 2.0F);
			app.ui().click(std::nullopt,
				{"", 0, ui::Point{static_cast<int>(std::lround(at.x)), static_cast<int>(std::lround(at.y))}},
				ui::MouseButton::Left, 1, modifiers);
		}

		void rightClick(uint64_t track)
		{
			app.ui().click(std::nullopt, {row(track) + " .track-name", 0, std::nullopt}, ui::MouseButton::Right, 1, {});
		}

		// Waits until the track list's context menu shows.
		void menuOpen()
		{
			REQUIRE(app.waitUntil([&] { return elements(app, "#track-list-menu").at(0).at("visible").get<bool>(); }));
		}

		bool itemDisabled(const std::string& command)
		{
			return elements(app, menuItem(command)).at(0).at("attributes").contains("disabled");
		}

		// Chooses the item of the open menu once it is enabled: it follows rows built again behind the menu when the
		// shell steps.
		void choose(const std::string& command)
		{
			REQUIRE(app.waitUntil([&] { return !itemDisabled(command); }));
			click(menuItem(command));
		}

		Json box(const std::string& selector)
		{
			const Json found = elements(app, selector);
			REQUIRE(found.size() == 1);
			return found[0].at("box");
		}

		test::UiApp app;
		ui::EventDisplay& display;
		ui::TrackList& list;
	};
}

TEST_CASE("the track list shows a row per track, and its controls change the tracks' channels", "[ui]")
{
	Tracks tracks;
	const uint64_t audio = tracks.add({{"type", "audio"}, {"name", "Vox"}});
	const uint64_t instrument = tracks.add({{"type", "instrument"}});
	const uint64_t group = tracks.add({{"type", "group"}});
	const uint64_t marker = tracks.add({{"type", "marker"}});
	tracks.rows(4);
	CHECK(elements(tracks.app, row(audio) + " .track-name").at(0).value("text", "") == "Vox");
	// The rows are as high as the event display's lanes and level with them.
	const Json first = tracks.box(row(audio));
	CHECK(first.at("height").get<int>() == static_cast<int>(ui::g_trackHeight));
	CHECK(first.at("y") == elements(tracks.app, "event-lanes.events").at(0).at("box").at("y"));

	// Each type's controls: audio and instrument tracks record and monitor, groups don't, marker tracks have their
	// own (markertrack_ui_tests.cpp). Audio and group tracks also have the Channel Configuration button (#169), and
	// tracks with a channel have Write Automation by default (#122). Tracks with lanes have Show Lanes (#3371).
	CHECK(elements(tracks.app, row(audio) + " button[control]").size() == 8);
	CHECK(elements(tracks.app, row(instrument) + " button[control]").size() == 9);
	CHECK(elements(tracks.app, row(audio) + " button.write").size() == 1);
	CHECK(elements(tracks.app, row(instrument) + " button.record").size() == 1);
	CHECK(elements(tracks.app, row(group) + " button.mute").size() == 1);
	CHECK(elements(tracks.app, row(group) + " button.record").empty());
	CHECK(elements(tracks.app, row(group) + " button[control=channelConfiguration]").size() == 1);
	CHECK(elements(tracks.app, row(marker) + " button[control]").size() == 3);
	CHECK(elements(tracks.app, row(marker) + " button.mute").empty());

	// Every button sets its channel's switch, and shows it.
	for (const char* control : {"mute", "solo", "record", "monitor"})
	{
		INFO(control);
		const std::string key = std::string(control) == "record" ? "recordEnable" : control;
		const std::string button = row(audio) + " button." + control;
		tracks.click(button);
		REQUIRE(tracks.app.waitUntil([&] { return tracks.channel(audio).at(key) == true; }));
		REQUIRE(tracks.app.waitUntil([&] { return hasClass(elements(tracks.app, button).at(0), "checked"); }));
		// From another client, too.
		tracks.app.call("channel.set", {{"channel", tracks.channel(audio).at("id")}, {key, false}});
		REQUIRE(tracks.app.waitUntil([&] { return !hasClass(elements(tracks.app, button).at(0), "checked"); }));
	}
	// An instrument track's record button arms it for MIDI recording.
	tracks.click(row(instrument) + " button.record");
	REQUIRE(tracks.app.waitUntil([&] { return tracks.channel(instrument).at("recordEnable") == true; }));

	// Read switches the track's automation lanes; without lanes it's disabled.
	const std::string read = row(instrument) + " button.read";
	CHECK(elements(tracks.app, read).at(0).at("attributes").contains("disabled"));
	const Json lane = tracks.app.call("automationLane.add", {{"track", instrument}, {"target", {{"type", "volume"}}}});
	REQUIRE(tracks.app.waitUntil([&] { return hasClass(elements(tracks.app, read).at(0), "checked"); }));
	tracks.click(read);
	REQUIRE(tracks.app.waitUntil(
		[&]
		{
			return tracks.app.call("automationLane.list", {{"track", instrument}}).at("lanes")[0].at("read") == false;
		}));
	CHECK(lane.at("lane").at("read") == true);
}

// #1852: a row button shows what its click sends at once, as the inspector's toggles do, and keeps showing it while
// the command is out: a project read from before the command doesn't take it back.
TEST_CASE("the track list's buttons show their click at once, also against a project read from before it", "[ui]")
{
	test::CommandHolds holds; // declared before the app: its engine's command thread waits in hold()
	Tracks tracks;
	const test::ReleaseHolds releaseHolds{holds};
	tracks.app.engine().registerCommand(
		{"test.hold", 1, "Waits for the test to release it.", engine::CommandInfo{}.parameters, Json::object(), false},
		[&holds](engine::CommandContext&) { return holds.hold(); });
	engine::Client holder(tracks.app.engine(), "holder");
	ui::EngineBinding& binding = tracks.app.appUi().binding();
	const uint64_t audio = tracks.add({{"type", "audio"}, {"name", "Vox"}});
	const uint64_t other = tracks.add({{"type", "audio"}, {"name", "Bass"}});
	const uint64_t tempo = tracks.add({{"type", "tempo"}});
	const uint64_t transpose = tracks.add({{"type", "transpose"}, {"timeBase", "linear"}});
	const uint64_t chord = tracks.add({{"type", "chord"}});
	tracks.rows(5);
	const Json audioChannel = tracks.channel(audio).at("id");
	const Json otherChannel = tracks.channel(other).at("id");
	const auto checked = [&tracks](uint64_t track, const char* control, const char* state = "checked")
	{ return hasClass(elements(tracks.app, row(track) + " button." + control).at(0), state); };
	REQUIRE(tracks.app.waitUntil(
		[&]
		{
			return elements(tracks.app, row(tempo) + " button.tempoTrack").size() == 1 &&
				elements(tracks.app, row(transpose) + " button.transposeMute").size() == 1 &&
				elements(tracks.app, row(transpose) + " button.timeBase").size() == 1 &&
				elements(tracks.app, row(chord) + " button.chordMute").size() == 1;
		}));
	REQUIRE(tracks.app.waitUntil([&] { return checked(transpose, "timeBase"); }));
	// The audio track's automation shown, a volume lane with a point, with its own Read on.
	const Json lane =
		tracks.app.call("automationLane.add", {{"track", audio}, {"target", {{"type", "volume"}}}}).at("lane").at("id");
	tracks.app.call("automationPoint.add", {{"lane", lane}, {"points", {{{"position", 0}, {"value", -6.0}}}}});
	REQUIRE(tracks.app.waitUntil([&] { return checked(audio, "read"); })); // the list has read the lane
	tracks.click(row(audio) + " .automation-toggle");
	const std::string laneRead = row(audio) + " .automation-read";
	const auto laneReads = [&tracks, &laneRead]
	{
		const Json found = elements(tracks.app, laneRead);
		return found.size() == 1 && hasClass(found.at(0), "checked");
	};
	REQUIRE(tracks.app.waitUntil(laneReads));
	tracks.list.select({audio});
	// Nothing is still out (#1904): neither a step from above nor a read. A view that is still reading when the change
	// below comes reads it only once its read is in, and that read would queue behind the second hold.
	tracks.app.shell().step(std::chrono::milliseconds(0)); // the views follow the selection
	REQUIRE(tracks.app.waitUntil([&] { return binding.waiting() == 0; }));
	// The channel in the project that the list shows.
	const auto shown = [&tracks](const Json& channel)
	{
		const Json& channels = tracks.display.project().at("channels");
		const auto found = std::find_if(
			channels.begin(), channels.end(), [&channel](const Json& each) { return each.at("id") == channel; });
		REQUIRE(found != channels.end());
		return *found;
	};

	// A change from another client, whose history.changed waits in the binding until the shell steps: the read that
	// the display sends for it then queues behind a hold, and the clicks' commands behind a second one. A track's, as
	// a channel's alone comes with its channel.changed, without a read (#1881).
	tracks.app.call("track.set", {{"track", other}, {"name", "Bass 2"}});
	holder.send("test.hold");
	REQUIRE(holds.waitEntered(1));
	tracks.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(binding.waiting("project.get") != 0);
	holder.send("test.hold");

	// Each click shows at once, while the engine has none of them.
	tracks.click(row(audio) + " button.mute");
	CHECK(checked(audio, "mute"));
	tracks.click(row(audio) + " button.solo");
	CHECK(checked(audio, "solo"));
	tracks.click(row(other) + " button.solo", {"alt"}); // solo defeat
	CHECK(checked(other, "solo", "defeated"));
	CHECK(!checked(other, "solo"));
	// A second click goes from what the first one shows, not from the project read before it.
	tracks.click(row(other) + " button.mute");
	CHECK(checked(other, "mute"));
	tracks.click(row(other) + " button.mute");
	CHECK(!checked(other, "mute"));
	CHECK(binding.waiting("channel.set") == 5);
	tracks.click(laneRead);
	CHECK(!laneReads());
	// Track Read Automation sends one history.transaction; Switch Time Base on a linear track sends musical; and
	// the project-wide switches of the tempo, transpose and chord tracks send their commands.
	tracks.click(row(audio) + " button.read");
	CHECK(!checked(audio, "read"));
	tracks.click(row(transpose) + " button.timeBase");
	CHECK(!checked(transpose, "timeBase"));
	tracks.click(row(tempo) + " button.tempoTrack");
	CHECK(checked(tempo, "tempoTrack"));
	tracks.click(row(transpose) + " button.transposeMute");
	CHECK(checked(transpose, "transposeMute"));
	tracks.click(row(chord) + " button.chordMute");
	CHECK(checked(chord, "chordMute"));
	CHECK(binding.waiting("history.transaction") == 1);
	CHECK(binding.waiting("track.set") == 1);
	CHECK(binding.waiting("project.set") == 1);
	CHECK(binding.waiting("transpose.setTrack") == 1);
	CHECK(binding.waiting("chord.setTrack") == 1);
	// The clicks left the track selection as it was: the buttons work on their own rows.
	CHECK(tracks.list.selection() == std::vector<uint64_t>{audio});

	// The read from before the clicks comes in: the buttons stay as clicked.
	holds.release(1);
	REQUIRE(holds.waitEntered(2));
	REQUIRE(tracks.app.waitUntil([&] { return binding.waiting("project.get") == 0; }));
	REQUIRE(tracks.display.project().at("tracks").at(1).at("name") == "Bass 2");
	REQUIRE(shown(audioChannel).at("mute") == false);
	CHECK(checked(audio, "mute"));
	CHECK(checked(audio, "solo"));
	CHECK(checked(other, "solo", "defeated"));
	CHECK(!checked(other, "mute"));
	CHECK(!laneReads());
	CHECK(!checked(audio, "read"));
	CHECK(!checked(transpose, "timeBase"));
	CHECK(checked(tempo, "tempoTrack"));
	CHECK(checked(transpose, "transposeMute"));
	CHECK(checked(chord, "chordMute"));

	// The engine takes them, and the reads after them agree.
	holds.release(2);
	REQUIRE(tracks.app.waitUntil(
		[&]
		{
			return binding.waiting("channel.set") == 0 && binding.waiting("project.get") == 0 &&
				binding.waiting("history.transaction") == 0 && binding.waiting("track.set") == 0 &&
				binding.waiting("project.set") == 0 && binding.waiting("transpose.setTrack") == 0 &&
				binding.waiting("chord.setTrack") == 0 && shown(audioChannel).at("mute") == true &&
				shown(otherChannel).at("soloDefeat") == true;
		}));
	const Json audioNow = tracks.channel(audio);
	const Json otherNow = tracks.channel(other);
	CHECK(audioNow.at("mute") == true);
	CHECK(audioNow.at("solo") == true);
	CHECK(otherNow.at("soloDefeat") == true);
	CHECK(otherNow.at("mute") == false);
	CHECK(tracks.track(transpose).at("timeBase") == "musical");
	CHECK(tracks.app.call("project.get").at("tempoTrackActive") == true);
	CHECK(tracks.app.call("transpose.get").at("mute") == true);
	CHECK(tracks.app.call("chord.get").at("mute") == true);
	CHECK(checked(audio, "mute"));
	CHECK(checked(audio, "solo"));
	CHECK(checked(other, "solo", "defeated"));
	CHECK(!checked(other, "mute"));
	CHECK(!checked(audio, "read"));
	CHECK(!checked(transpose, "timeBase"));
	CHECK(checked(tempo, "tempoTrack"));
	CHECK(checked(transpose, "transposeMute"));
	CHECK(checked(chord, "chordMute"));
	REQUIRE(tracks.app.waitUntil([&] { return binding.waiting("automationLane.set") == 0; }));
	CHECK(tracks.app.call("automationLane.list", {{"track", audio}}).at("lanes")[0].at("read") == false);
	CHECK(!laneReads());
}

TEST_CASE("a click held on a track's S switches solo defeat", "[ui]")
{
	Tracks tracks;
	const uint64_t other = tracks.add({{"type", "audio"}});
	tracks.rows(1);
	// As Alt-click does (reference manual p. 466); a short click solos.
	const std::string solo = row(other) + " button.solo";
	tracks.app.ui().press(std::nullopt, {solo, 0, std::nullopt}, ui::MouseButton::Left);
	auto* clock = dynamic_cast<ui::SystemInterface*>(Rml::GetSystemInterface());
	REQUIRE(clock != nullptr);
	clock->advance(1.0);
	tracks.app.ui().release(std::nullopt, {solo, 0, std::nullopt}, ui::MouseButton::Left);
	REQUIRE(tracks.app.waitUntil([&] { return tracks.channel(other).at("soloDefeat") == true; }));
	CHECK(tracks.channel(other).at("solo") == false);
	CHECK(hasClass(elements(tracks.app, solo).at(0), "defeated"));
	clock->advance(1.0); // no double click with the press before
	tracks.click(solo);
	REQUIRE(tracks.app.waitUntil([&] { return tracks.channel(other).at("solo") == true; }));
	CHECK(tracks.channel(other).at("soloDefeat") == true);
}

// #1852: what the engine makes of a click wins over what the click showed: an exclusive solo turns the other
// channels' solo off, and the reads after the clicks agree.
TEST_CASE("the track list's buttons end with what the engine made of the click", "[ui]")
{
	test::CommandHolds holds; // declared before the app: its engine's command thread waits in hold()
	Tracks tracks;
	const test::ReleaseHolds releaseHolds{holds};
	tracks.app.engine().registerCommand(
		{"test.hold", 1, "Waits for the test to release it.", engine::CommandInfo{}.parameters, Json::object(), false},
		[&holds](engine::CommandContext&) { return holds.hold(); });
	engine::Client holder(tracks.app.engine(), "holder");
	tracks.app.call("audio.setDevice", {{"blockSize", 64}, {"inputChannels", 0}});
	const uint64_t audio = tracks.add({{"type", "audio"}});
	const uint64_t other = tracks.add({{"type", "audio"}});
	const uint64_t synth =
		tracks.add({{"type", "instrument"}, {"instrument", "testSynth"}, {"timeBase", "linear"}, {"name", "Synth"}});
	const Json part = tracks.app.call("midiPart.add", {{"track", synth}, {"position", 0}, {"length", 4800}});
	tracks.app.call("note.add",
		{{"part", part.at("part").at("id")},
			{"notes", {{{"position", 0}, {"length", 4800}, {"pitch", 60}, {"velocity", 0.8}}}}});
	tracks.app.call("channel.set", {{"channel", tracks.channel(other).at("id")}, {"solo", true}});
	tracks.rows(3);
	const auto checked = [&tracks](uint64_t track, const char* control)
	{ return hasClass(elements(tracks.app, row(track) + " button." + control).at(0), "checked"); };
	REQUIRE(tracks.app.waitUntil([&] { return checked(other, "solo"); }));

	// Exclusive solo (Ctrl): the clicked button shows at once, the other channel's solo goes off with the engine, and
	// the click leaves the track selection as it was.
	tracks.click(row(audio) + " .track-name");
	REQUIRE(tracks.list.selection() == std::vector<uint64_t>{audio});
	holder.send("test.hold");
	REQUIRE(holds.waitEntered(1));
	tracks.click(row(audio) + " button.solo", {"ctrl"});
	CHECK(checked(audio, "solo"));
	CHECK(tracks.list.selection() == std::vector<uint64_t>{audio});
	holds.release(1);
	REQUIRE(tracks.app.waitUntil([&] { return !checked(other, "solo"); }));
	CHECK(checked(audio, "solo"));
	CHECK(tracks.channel(other).at("solo") == false);
	CHECK(tracks.channel(audio).at("solo") == true);

	// A frozen track's Record Enable is disabled, and a click on it sends nothing. A Mute the engine took meanwhile
	// shows with its channel.changed, also without a read (#1881).
	const std::chrono::seconds rendering(60);
	tracks.app.call("track.freeze", {{"tracks", {synth}}});
	REQUIRE(
		tracks.app.waitUntil([&] { return hasClass(elements(tracks.app, row(synth)).at(0), "frozen"); }, rendering));
	ui::EngineBinding& binding = tracks.app.appUi().binding();
	const Json audioChannel = tracks.channel(audio).at("id");
	REQUIRE(tracks.app.waitUntil([&] { return binding.waiting("project.get") == 0; }));
	tracks.click(row(synth) + " button.record");
	CHECK(!checked(synth, "record"));
	CHECK(elements(tracks.app, row(synth) + " button.record").at(0).at("attributes").contains("disabled"));
	holder.send("test.hold");
	REQUIRE(holds.waitEntered(2));
	tracks.click(row(audio) + " button.mute");
	CHECK(checked(audio, "mute"));
	holds.release(2);
	REQUIRE(tracks.app.waitUntil([&] { return binding.waiting("channel.set") == 0; }));
	CHECK(checked(audio, "mute"));
	const auto shownMute = [&tracks, &audioChannel]
	{
		for (const Json& channel : tracks.display.project().at("channels"))
			if (channel.at("id") == audioChannel)
				return channel.at("mute").get<bool>();
		return false;
	};
	CHECK(shownMute());
	CHECK(binding.waiting("project.get") == 0);
	CHECK(tracks.channel(synth).at("recordEnable") == false);
}

// #1880: another project drops the clicks the track list still holds for the old project's tracks.
TEST_CASE("the track list drops pending clicks when another project opens", "[ui]")
{
	test::CommandHolds holds;
	Tracks tracks;
	const test::ReleaseHolds releaseHolds{holds};
	tracks.app.engine().registerCommand(
		{"test.hold", 1, "Waits for the test to release it.", engine::CommandInfo{}.parameters, Json::object(), false},
		[&holds](engine::CommandContext&) { return holds.hold(); });
	engine::Client holder(tracks.app.engine(), "holder");
	const uint64_t audio = tracks.add({{"type", "audio"}, {"name", "Vox"}});
	tracks.rows(1);
	ui::EngineBinding& binding = tracks.app.appUi().binding();
	const auto checked = [&tracks, audio]
	{ return hasClass(elements(tracks.app, row(audio) + " button.mute").at(0), "checked"); };
	REQUIRE(tracks.app.waitUntil([&] { return elements(tracks.app, row(audio) + " button.mute").size() == 1; }));
	REQUIRE(tracks.app.waitUntil([&] { return binding.waiting() == 0; }));
	tracks.app.shell().step(std::chrono::milliseconds(0));

	// The engine is held while a new project and a setting change queue, then a second hold: the clicks queue behind
	// it, still out when the UI processes project.reset and the setting change that shows the rows' state.
	holder.send("test.hold");
	REQUIRE(holds.waitEntered(1));
	holder.send("project.new");
	holder.send("settings.set", {{"key", "ui.colorizeTracks"}, {"value", true}});
	holder.send("test.hold");
	tracks.click(row(audio) + " button.mute");
	tracks.click(row(audio) + " button.mute");
	tracks.click(row(audio) + " button.mute");
	CHECK(checked());
	holds.release(1);
	REQUIRE(holds.waitEntered(2));
	tracks.app.shell().step(std::chrono::milliseconds(0));
	CHECK(!checked()); // the new project dropped the old project's pending click
	holds.release(2);
	REQUIRE(tracks.app.waitUntil([&] { return binding.waiting() == 0; }));
	tracks.rows(0);
}

// #1880: a refused command keeps a later click of the same switch that is still out.
TEST_CASE("a refused track list click keeps a later click still out", "[ui]")
{
	test::CommandHolds holds;
	Tracks tracks;
	const test::ReleaseHolds releaseHolds{holds};
	tracks.app.engine().registerCommand(
		{"test.hold", 1, "Waits for the test to release it.", engine::CommandInfo{}.parameters, Json::object(), false},
		[&holds](engine::CommandContext&) { return holds.hold(); });
	engine::Client holder(tracks.app.engine(), "holder");
	const uint64_t audio = tracks.add({{"type", "audio"}, {"name", "Vox"}});
	tracks.rows(1);
	ui::EngineBinding& binding = tracks.app.appUi().binding();
	const auto checked = [&tracks, audio]
	{ return hasClass(elements(tracks.app, row(audio) + " button.mute").at(0), "checked"); };
	REQUIRE(tracks.app.waitUntil([&] { return elements(tracks.app, row(audio) + " button.mute").size() == 1; }));
	REQUIRE(tracks.app.waitUntil([&] { return binding.waiting() == 0; }));

	// The engine is held while the track is removed and a second hold: the first click's command runs on the removed
	// track and is refused, while two later clicks wait behind the second hold.
	holder.send("test.hold");
	REQUIRE(holds.waitEntered(1));
	holder.send("track.remove", {{"track", audio}});
	tracks.click(row(audio) + " button.mute");
	holder.send("test.hold");
	tracks.click(row(audio) + " button.mute");
	tracks.click(row(audio) + " button.mute");
	CHECK(checked());
	holds.release(1);
	REQUIRE(holds.waitEntered(2));
	tracks.app.shell().step(std::chrono::milliseconds(0));
	CHECK(checked()); // the later click stayed shown though the first command was refused
	holds.release(2);
	REQUIRE(tracks.app.waitUntil([&] { return binding.waiting() == 0; }));
	tracks.rows(0);
}

TEST_CASE("tracks are selected with clicks and the arrow keys, renamed with a double click and moved by a drag", "[ui]")
{
	Tracks tracks;
	const uint64_t a = tracks.add({{"type", "audio"}, {"name", "A"}});
	const uint64_t b = tracks.add({{"type", "audio"}, {"name", "B"}});
	const uint64_t c = tracks.add({{"type", "midi"}, {"name", "C"}});
	tracks.rows(3);

	tracks.click(row(a) + " .track-name");
	CHECK(tracks.list.selection() == std::vector<uint64_t>{a});
	CHECK(hasClass(elements(tracks.app, row(a)).at(0), "selected"));
	tracks.click(row(c) + " .track-name", {"ctrl"});
	CHECK(tracks.list.selection() == std::vector<uint64_t>{a, c});
	tracks.click(row(a) + " .track-name");
	tracks.click(row(c) + " .track-name", {"shift"});
	CHECK(tracks.list.selection() == std::vector<uint64_t>{a, b, c});
	// Shift-click on a selected track deselects it (reference manual p. 219); on one that isn't selected, it selects
	// the range from the last one clicked.
	tracks.click(row(b) + " .track-name", {"shift"});
	CHECK(tracks.list.selection() == std::vector<uint64_t>{a, c});
	CHECK(!hasClass(elements(tracks.app, row(b)).at(0), "selected"));
	tracks.click(row(b) + " .track-name", {"shift"});
	CHECK(tracks.list.selection() == std::vector<uint64_t>{a, b});

	// The arrow keys step through the tracks, in the list and wherever the project window has the focus.
	tracks.click(row(a) + " .track-name");
	tracks.app.ui().key(std::nullopt, "Down");
	tracks.app.shell().step(std::chrono::milliseconds(0));
	CHECK(tracks.list.selection() == std::vector<uint64_t>{b});
	tracks.app.keys().run("track.selectNext", Json::object(), tracks.app.main(), nullptr);
	CHECK(tracks.list.selection() == std::vector<uint64_t>{c});
	tracks.app.keys().run("track.selectPrevious", Json::object(), tracks.app.main(), nullptr);
	CHECK(tracks.list.selection() == std::vector<uint64_t>{b});

	// A double click on the name renames the track with Enter; Escape keeps the name.
	tracks.click(row(b) + " .track-name", {}, 2);
	REQUIRE(hasClass(elements(tracks.app, row(b)).at(0), "renaming"));
	CHECK(elements(tracks.app, row(b) + " input").at(0).at("visible").get<bool>());
	tracks.app.ui().text(std::nullopt, "Bass");
	tracks.app.ui().key(std::nullopt, "Enter");
	REQUIRE(tracks.app.waitUntil([&] { return tracks.track(b).at("name") == "Bass"; }));
	REQUIRE(tracks.app.waitUntil(
		[&] { return elements(tracks.app, row(b) + " .track-name").at(0).value("text", "") == "Bass"; }));
	tracks.list.rename(c);
	tracks.app.shell().step(std::chrono::milliseconds(0));
	tracks.app.ui().text(std::nullopt, "Strings");
	tracks.app.ui().key(std::nullopt, "Escape");
	tracks.app.shell().step(std::chrono::milliseconds(0));
	CHECK(!hasClass(elements(tracks.app, row(c)).at(0), "renaming"));
	CHECK(tracks.track(c).at("name") == "C");

	// A drag moves the selected tracks: A below the middle of C goes last, in one undo step.
	tracks.click(row(a) + " .track-name");
	const Json from = tracks.box(row(a));
	const Json to = tracks.box(row(c));
	const ui::Point start{from.at("x").get<int>() + 20, from.at("y").get<int>() + 10};
	const ui::Point end{to.at("x").get<int>() + 20, to.at("y").get<int>() + 30};
	tracks.app.ui().drag(std::nullopt, {"", 0, start}, {"", 0, end});
	REQUIRE(tracks.app.waitUntil([&] { return tracks.order() == std::vector<uint64_t>{b, c, a}; }));
	tracks.app.call("history.undo");
	CHECK(tracks.order() == std::vector<uint64_t>{a, b, c});
}

TEST_CASE(
	"Up and Down step the tracks and select their first parts, also from the event display; Alt+F2 renames", "[ui]")
{
	Tracks tracks;
	const uint64_t a = tracks.add({{"type", "midi"}, {"name", "A"}});
	const uint64_t b = tracks.add({{"type", "midi"}, {"name", "B"}}); // empty
	const uint64_t c = tracks.add({{"type", "midi"}, {"name", "C"}});
	const auto part = [&tracks](uint64_t track, int64_t position)
	{
		return tracks.app.call("midiPart.add", {{"track", track}, {"position", position}, {"length", 4 * g_quarter}})
			.at("part")
			.at("id")
			.get<uint64_t>();
	};
	const uint64_t first = part(a, 0);
	const uint64_t later = part(c, 8 * g_quarter); // added first, but the first part on C is the earlier one
	const uint64_t earlier = part(c, 0);
	tracks.rows(3);
	REQUIRE(tracks.app.waitUntil([&] { return tracks.display.project().at("midiParts").size() == 3; }));
	using Ids = std::vector<uint64_t>;

	// A click on A's part gives the event display the focus; the keys go to the project window's key commands.
	tracks.click(row(a) + " .track-name");
	const Json lanes = elements(tracks.app, "event-lanes.events").at(0).at("box");
	const Json rowA = tracks.box(row(a));
	tracks.app.ui().click(std::nullopt,
		{"", 0, ui::Point{lanes.at("x").get<int>() + 10, rowA.at("y").get<int>() + (rowA.at("height").get<int>() / 2)}},
		ui::MouseButton::Left, 1, {});
	tracks.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(tracks.display.selection() == Ids{first});
	const auto press = [&tracks](const char* keys)
	{
		tracks.app.ui().key(std::nullopt, keys);
		tracks.app.shell().step(std::chrono::milliseconds(0));
	};

	// Down selects B and keeps the part selected, as B has none; then C and its first part, by position.
	press("Down");
	CHECK(tracks.list.selection() == Ids{b});
	CHECK(tracks.display.selection() == Ids{first});
	press("Down");
	CHECK(tracks.list.selection() == Ids{c});
	CHECK(tracks.display.selection() == Ids{earlier});
	press("Up");
	press("Up");
	CHECK(tracks.list.selection() == Ids{a});
	CHECK(tracks.display.selection() == Ids{first});

	// In the track list, too.
	tracks.click(row(b) + " .track-name");
	CHECK(tracks.display.selection() == Ids{first});
	press("Down");
	CHECK(tracks.list.selection() == Ids{c});
	CHECK(tracks.display.selection() == Ids{earlier});
	// Shift extends the list's selection, and selects no parts.
	press("Shift+Up");
	CHECK(tracks.list.selection() == Ids{b, c});
	CHECK(tracks.display.selection() == Ids{earlier});

	// Without a selected part, they only select tracks.
	tracks.display.select({});
	press("Up");
	CHECK(tracks.list.selection() == Ids{a});
	CHECK(tracks.display.selection().empty());

	// With the user setting ui.upDownSelectsTracksOnly they leave the parts alone (p. 218).
	tracks.app.call("settings.set", {{"key", "ui.upDownSelectsTracksOnly"}, {"value", true}});
	REQUIRE(tracks.app.waitUntil([&] { return tracks.list.upDownSelectsTracksOnly(); }));
	tracks.display.select({later});
	press("Down");
	press("Down");
	CHECK(tracks.list.selection() == Ids{c});
	CHECK(tracks.display.selection() == Ids{later});
	press("Up");
	CHECK(tracks.list.selection() == Ids{b});
	CHECK(tracks.display.selection() == Ids{later});
	tracks.app.call("settings.set", {{"key", "ui.upDownSelectsTracksOnly"}, {"value", false}});
	REQUIRE(tracks.app.waitUntil([&] { return !tracks.list.upDownSelectsTracksOnly(); }));

	// Alt+F2 renames the selected track, also with the focus in the event display.
	tracks.click(row(a) + " .track-name");
	tracks.app.ui().click(std::nullopt,
		{"", 0, ui::Point{lanes.at("x").get<int>() + 10, rowA.at("y").get<int>() + (rowA.at("height").get<int>() / 2)}},
		ui::MouseButton::Left, 1, {});
	tracks.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(tracks.display.selection() == Ids{first});
	press("Alt+F2");
	REQUIRE(hasClass(elements(tracks.app, row(a)).at(0), "renaming"));
	tracks.app.ui().text(std::nullopt, "Lead");
	press("Enter");
	REQUIRE(tracks.app.waitUntil([&] { return tracks.track(a).at("name") == "Lead"; }));
}

TEST_CASE(
	"Up and Down with several tracks selected step from the topmost or bottommost, and at the ends change nothing",
	"[ui]")
{
	Tracks tracks;
	const uint64_t a = tracks.add({{"type", "midi"}, {"name", "A"}});
	const uint64_t b = tracks.add({{"type", "midi"}, {"name", "B"}});
	const uint64_t c = tracks.add({{"type", "midi"}, {"name", "C"}});
	const uint64_t d = tracks.add({{"type", "midi"}, {"name", "D"}});
	const auto part = [&tracks](uint64_t track)
	{
		return tracks.app.call("midiPart.add", {{"track", track}, {"position", 0}, {"length", 480}})
			.at("part")
			.at("id")
			.get<uint64_t>();
	};
	const uint64_t firstA = part(a);
	const uint64_t firstB = part(b);
	const uint64_t firstC = part(c);
	part(d);
	tracks.rows(4);
	REQUIRE(tracks.app.waitUntil([&] { return tracks.display.project().at("midiParts").size() == 4; }));
	using Ids = std::vector<uint64_t>;
	const auto press = [&tracks](const char* keys)
	{
		tracks.app.ui().key(std::nullopt, keys);
		tracks.app.shell().step(std::chrono::milliseconds(0));
	};

	// Several selected: Up goes above the topmost, Down below the bottommost, and that track alone stays selected.
	tracks.click(row(a) + " .track-name");
	tracks.click(row(b) + " .track-name", {"ctrl"});
	REQUIRE(tracks.list.selection() == Ids{a, b});
	tracks.display.select({firstB});
	press("Up"); // at the first track nothing changes, and no other track's event is selected
	CHECK(tracks.list.selection() == Ids{a, b});
	CHECK(tracks.display.selection() == Ids{firstB});
	press("Down");
	CHECK(tracks.list.selection() == Ids{c});
	CHECK(tracks.display.selection() == Ids{firstC});

	tracks.click(row(b) + " .track-name");
	tracks.click(row(d) + " .track-name", {"ctrl"});
	REQUIRE(tracks.list.selection() == Ids{b, d});
	press("Down"); // at the last track nothing changes
	CHECK(tracks.list.selection() == Ids{b, d});
	CHECK(tracks.display.selection() == Ids{firstC});
	press("Up");
	CHECK(tracks.list.selection() == Ids{a});
	CHECK(tracks.display.selection() == Ids{firstA});

	// The key commands do the same.
	tracks.click(row(a) + " .track-name");
	tracks.click(row(b) + " .track-name", {"ctrl"});
	REQUIRE(tracks.list.selection() == Ids{a, b});
	tracks.app.keys().run("track.selectNext", Json::object(), tracks.app.main(), nullptr);
	tracks.app.shell().step(std::chrono::milliseconds(0));
	CHECK(tracks.list.selection() == Ids{c});
}

TEST_CASE(
	"Remove Selected Tracks warns before it removes tracks that aren't empty, unless the user turned it off", "[ui]")
{
	Tracks tracks;
	const uint64_t empty = tracks.add({{"type", "audio"}, {"name", "Empty"}});
	const uint64_t full = tracks.add({{"type", "midi"}, {"name", "Full"}});
	const uint64_t folder = tracks.add({{"type", "folder"}, {"name", "Band"}});
	const uint64_t inside = tracks.add({{"type", "midi"}, {"parent", folder}});
	for (const uint64_t track : {full, inside})
		tracks.app.call("midiPart.add", {{"track", track}, {"position", 0}, {"length", 1000}});
	tracks.rows(4);
	const auto warning = [&tracks] { return elements(tracks.app, "#remove-tracks-dialog"); };
	const auto remove = [&tracks]
	{
		tracks.app.keys().run("track.removeSelected", Json::object(), tracks.app.main(), nullptr);
		tracks.app.shell().step(std::chrono::milliseconds(0));
	};
	CHECK(tracks.list.warnsBeforeRemoving());

	// Empty tracks go without a warning.
	tracks.click(row(empty) + " .track-name");
	remove();
	tracks.rows(3);
	CHECK(warning().empty());

	// A track with a part: the warning, and Cancel keeps it.
	tracks.click(row(full) + " .track-name");
	remove();
	REQUIRE(warning().size() == 1);
	CHECK(warning().at(0).at("visible").get<bool>());
	tracks.click("#remove-tracks-dialog button[result=\"cancel\"]");
	REQUIRE(tracks.app.waitUntil([&] { return warning().empty(); }));
	CHECK(tracks.order() == std::vector<uint64_t>{full, folder, inside});
	// Remove removes it, in one undo step.
	remove();
	tracks.click("#remove-tracks");
	tracks.rows(2);
	CHECK(warning().empty());
	tracks.app.call("history.undo");
	tracks.rows(3);

	// A folder warns for what the tracks inside it hold; "Don't warn again" turns the user setting off.
	tracks.click(row(folder) + " .track-name");
	remove();
	REQUIRE(warning().size() == 1);
	tracks.click("#remove-tracks-dont-warn");
	tracks.click("#remove-tracks");
	tracks.rows(1);
	CHECK(tracks.app.call("settings.get", {{"key", "ui.removeTracksWarning"}}).at("value") == false);
	REQUIRE(tracks.app.waitUntil([&] { return !tracks.list.warnsBeforeRemoving(); }));

	// Then tracks that aren't empty go without one.
	tracks.click(row(full) + " .track-name");
	remove();
	tracks.rows(0);
	CHECK(warning().empty());
	tracks.app.call("history.undo");
	tracks.rows(1);

	// Turned on again, by any client, it warns again.
	tracks.app.call("settings.set", {{"key", "ui.removeTracksWarning"}, {"value", true}});
	REQUIRE(tracks.app.waitUntil([&] { return tracks.list.warnsBeforeRemoving(); }));
	tracks.click(row(full) + " .track-name");
	remove();
	CHECK(warning().size() == 1);
	tracks.app.ui().key(std::nullopt, "Escape");
	REQUIRE(tracks.app.waitUntil([&] { return warning().empty(); }));
	CHECK(tracks.order() == std::vector<uint64_t>{full});
}

TEST_CASE("Remove Selected Tracks' warning follows other clients, its Cancel, and the track list's end", "[ui]")
{
	Tracks tracks;
	const uint64_t first = tracks.add({{"type", "midi"}, {"name", "First"}});
	const uint64_t second = tracks.add({{"type", "midi"}, {"name", "Second"}});
	for (const uint64_t track : {first, second})
		tracks.app.call("midiPart.add", {{"track", track}, {"position", 0}, {"length", 1000}});
	tracks.rows(2);
	const auto warning = [&tracks] { return elements(tracks.app, "#remove-tracks-dialog"); };
	const auto remove = [&tracks]
	{
		tracks.app.keys().run("track.removeSelected", Json::object(), tracks.app.main(), nullptr);
		tracks.app.shell().step(std::chrono::milliseconds(0));
	};
	REQUIRE(tracks.list.warnsBeforeRemoving());

	// "Don't show this warning again" with Cancel leaves the user setting on.
	tracks.click(row(first) + " .track-name");
	remove();
	REQUIRE(warning().size() == 1);
	tracks.click("#remove-tracks-dont-warn");
	tracks.click("#remove-tracks-dialog button[result=\"cancel\"]");
	REQUIRE(tracks.app.waitUntil([&] { return warning().empty(); }));
	CHECK(tracks.app.call("settings.get", {{"key", "ui.removeTracksWarning"}}).at("value") == true);
	CHECK(tracks.list.warnsBeforeRemoving());
	CHECK(tracks.order() == std::vector<uint64_t>{first, second});

	// Remove Selected Tracks does nothing while the dialog is already open, also for another selection.
	remove();
	REQUIRE(warning().size() == 1);
	tracks.list.select({second});
	remove();
	CHECK(warning().size() == 1);
	tracks.click("#remove-tracks-dialog button[result=\"cancel\"]");
	REQUIRE(tracks.app.waitUntil([&] { return warning().empty(); }));
	CHECK(tracks.order() == std::vector<uint64_t>{first, second});

	// A track that another client removes while the dialog is open is skipped; the rest still goes.
	tracks.list.select({first, second});
	remove();
	REQUIRE(warning().size() == 1);
	tracks.app.call("track.remove", {{"track", first}});
	REQUIRE(tracks.app.waitUntil([&] { return elements(tracks.app, "#track-list listitem").size() == 1; }));
	CHECK(warning().size() == 1);
	tracks.click("#remove-tracks");
	REQUIRE(tracks.app.waitUntil([&] { return warning().empty(); }));
	tracks.rows(0);
	CHECK(tracks.order().empty());

	// None left when Remove is chosen: no empty undo step.
	const uint64_t last = tracks.add({{"type", "midi"}, {"name", "Last"}});
	tracks.app.call("midiPart.add", {{"track", last}, {"position", 0}, {"length", 1000}});
	tracks.rows(1);
	tracks.list.select({last});
	remove();
	REQUIRE(warning().size() == 1);
	tracks.app.call("track.remove", {{"track", last}});
	REQUIRE(tracks.app.waitUntil([&] { return elements(tracks.app, "#track-list listitem").empty(); }));
	const Json before = tracks.app.call("history.get");
	tracks.click("#remove-tracks");
	REQUIRE(tracks.app.waitUntil([&] { return warning().empty(); }));
	CHECK(tracks.app.call("history.get") == before);

	// The dialog closes when the track list goes away.
	const uint64_t kept = tracks.add({{"type", "midi"}, {"name", "Kept"}});
	tracks.app.call("midiPart.add", {{"track", kept}, {"position", 0}, {"length", 1000}});
	tracks.rows(1);
	tracks.list.select({kept});
	remove();
	REQUIRE(warning().size() == 1);
	tracks.app.appUi().showProject();
	tracks.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(tracks.app.waitUntil([&] { return warning().empty(); }));
	CHECK(!tracks.app.call("project.get").at("tracks").empty());
}

TEST_CASE("the track list disables monitor and record enable on tracks a freeze locks", "[ui]")
{
	Tracks tracks;
	tracks.app.call("audio.setDevice", {{"blockSize", 64}, {"inputChannels", 0}});
	const uint64_t audio = tracks.add({{"type", "audio"}, {"name", "Audio"}});
	const uint64_t synth =
		tracks.add({{"type", "instrument"}, {"instrument", "testSynth"}, {"name", "Synth"}, {"timeBase", "linear"}});
	const uint64_t midi = tracks.add({{"type", "midi"}, {"name", "Keys"}});
	const uint64_t part = tracks.app.call("midiPart.add", {{"track", synth}, {"position", 0}, {"length", 4800}})
							  .at("part")
							  .at("id")
							  .get<uint64_t>();
	tracks.app.call("note.add",
		{{"part", part}, {"notes", {{{"position", 0}, {"length", 4800}, {"pitch", 60}, {"velocity", 0.8}}}}});
	tracks.app.call(
		"channel.set", {{"channel", tracks.channel(midi).at("id")}, {"output", tracks.channel(synth).at("id")}});
	tracks.rows(3);
	const auto disabled = [&tracks](uint64_t track, const char* control)
	{ return elements(tracks.app, row(track) + " button." + control).at(0).at("attributes").contains("disabled"); };
	const auto locked = [&disabled](uint64_t track) { return disabled(track, "record") && disabled(track, "monitor"); };
	CHECK(!locked(audio));
	CHECK(!locked(synth));
	CHECK(!locked(midi));

	const std::chrono::seconds rendering(60);
	tracks.app.call("track.freeze", {{"tracks", {synth}}});
	REQUIRE(
		tracks.app.waitUntil([&] { return hasClass(elements(tracks.app, row(synth)).at(0), "frozen"); }, rendering));
	REQUIRE(tracks.app.waitUntil([&] { return locked(synth); }));
	CHECK(locked(midi)); // it plays into the frozen instrument
	CHECK(!locked(audio));
	// A click on a disabled button does nothing.
	tracks.click(row(synth) + " button.record");
	CHECK(tracks.channel(synth).at("recordEnable") == false);

	// Unfreezing enables them again.
	tracks.app.call("track.unfreeze", {{"tracks", {synth}}});
	REQUIRE(tracks.app.waitUntil([&] { return !locked(synth) && !locked(midi); }, rendering));
	tracks.click(row(midi) + " button.record");
	REQUIRE(tracks.app.waitUntil([&] { return tracks.channel(midi).at("recordEnable") == true; }));
}

TEST_CASE("Remove Selected Tracks warns for every kind of content, each on a track that holds only that", "[ui]")
{
	Tracks tracks;
	const uint64_t event = tracks.add({{"type", "audio"}, {"name", "Event"}});
	const uint64_t media =
		tracks.app
			.call(
				"media.add", {{"path", "/audio/loop.wav"}, {"sampleRate", 48000.0}, {"channels", 2}, {"length", 96000}})
			.at("media")
			.at("id")
			.get<uint64_t>();
	tracks.app.call("audioEvent.add",
		{{"track", event}, {"clip", tracks.app.call("clip.add", {{"media", media}}).at("clip").at("id")},
			{"position", 0}});
	const uint64_t audioPart = tracks.add({{"type", "audio"}, {"name", "Audio part"}});
	tracks.app.call("audioPart.add", {{"track", audioPart}, {"position", 0}, {"length", 1000}});
	const uint64_t midiPart = tracks.add({{"type", "midi"}, {"name", "MIDI part"}});
	tracks.app.call("midiPart.add", {{"track", midiPart}, {"position", 0}, {"length", 1000}});
	const uint64_t markers = tracks.add({{"type", "marker"}, {"name", "Markers"}});
	tracks.app.call("marker.add", {{"track", markers}, {"position", 0}});
	const uint64_t automated = tracks.add({{"type", "audio"}, {"name", "Automation"}});
	tracks.app.call("automationLane.add", {{"track", automated}, {"target", {{"type", "volume"}}}});
	tracks.rows(5);
	const std::vector<uint64_t> all = tracks.order();
	const auto warning = [&tracks] { return elements(tracks.app, "#remove-tracks-dialog"); };
	REQUIRE(tracks.app.waitUntil([&] { return tracks.list.warnsBeforeRemoving(); }));

	// Each one alone asks first; Escape keeps it.
	for (const uint64_t track : all)
	{
		INFO(tracks.track(track).at("name").get<std::string>());
		tracks.click(row(track) + " .track-name");
		REQUIRE(tracks.list.selection() == std::vector<uint64_t>{track});
		tracks.app.keys().run("track.removeSelected", Json::object(), tracks.app.main(), nullptr);
		tracks.app.shell().step(std::chrono::milliseconds(0));
		REQUIRE(warning().size() == 1);
		tracks.app.ui().key(std::nullopt, "Escape");
		REQUIRE(tracks.app.waitUntil([&] { return warning().empty(); }));
		CHECK(tracks.order() == all);
	}
}

TEST_CASE("Remove Selected Tracks announces only a marker track that stays as the active one", "[ui]")
{
	Tracks tracks;
	const uint64_t first = tracks.add({{"type", "marker"}});  // active, goes
	const uint64_t second = tracks.add({{"type", "marker"}}); // would become active, goes too
	const uint64_t kept = tracks.add({{"type", "marker"}});
	tracks.app.call("marker.activateTrack", {{"track", first}});
	tracks.rows(3);
	REQUIRE(tracks.app.waitUntil(
		[&] { return tracks.display.project().value("activeMarkerTrack", uint64_t{0}) == first; }));
	engine::Client listener(tracks.app.engine());

	tracks.click(row(first) + " .track-name");
	tracks.click(row(second) + " .track-name", {"ctrl"});
	tracks.app.keys().run("track.removeSelected", Json::object(), tracks.app.main(), nullptr);
	tracks.app.shell().step(std::chrono::milliseconds(0));
	tracks.rows(1); // empty: no warning
	CHECK(tracks.app.call("project.get").at("activeMarkerTrack") == kept);
	std::vector<uint64_t> announced;
	while (const auto message = listener.poll())
		if (const auto* event = std::get_if<engine::Event>(&*message))
			if (event->name == "marker.trackActivated")
				announced.push_back(event->data.at("track").get<uint64_t>());
	CHECK(announced == std::vector<uint64_t>{kept});
}

TEST_CASE(
	"track heights follow drags of a row's lower edge, with Ctrl every track's, and the wheel scrolls the list", "[ui]")
{
	Tracks tracks;
	std::vector<uint64_t> ids;
	ids.reserve(30);
	for (int i = 0; i < 30; ++i)
		ids.push_back(tracks.add({{"type", "audio"}}));
	tracks.rows(30);

	const Json first = tracks.box(row(ids[0]));
	const int bottom = first.at("y").get<int>() + first.at("height").get<int>() - 2;
	const int x = first.at("x").get<int>() + 40;
	tracks.app.ui().drag(std::nullopt, {"", 0, ui::Point{x, bottom}}, {"", 0, ui::Point{x, bottom + 20}});
	CHECK(tracks.display.trackHeight(ids[0]) == Approx(ui::g_trackHeight + 20.0));
	CHECK(tracks.display.trackHeight(ids[1]) == Approx(ui::g_trackHeight));
	tracks.app.shell().step(std::chrono::milliseconds(0));
	CHECK(tracks.box(row(ids[0])).at("height").get<int>() == static_cast<int>(ui::g_trackHeight) + 20);
	CHECK(tracks.display.laneTops()[1] == Approx(ui::g_trackHeight + 20.0));

	const Json second = tracks.box(row(ids[1]));
	const int lower = second.at("y").get<int>() + second.at("height").get<int>() - 2;
	tracks.app.ui().drag(std::nullopt, {"", 0, ui::Point{x, lower}}, {"", 0, ui::Point{x, lower - 10}}, {"ctrl"});
	for (const uint64_t id : ids)
		CHECK(tracks.display.trackHeight(id) == Approx(ui::g_trackHeight - 10.0));

	// The wheel over the list scrolls the event display, and the rows with it.
	const int y = tracks.box(row(ids[0])).at("y").get<int>();
	tracks.app.ui().wheel(std::nullopt, {row(ids[0]), 0, std::nullopt}, 0.0F, 2.0F);
	tracks.app.shell().step(std::chrono::milliseconds(0));
	CHECK(tracks.display.view().top > 0.0);
	CHECK(tracks.box(row(ids[0])).at("y").get<int>() == y - static_cast<int>(tracks.display.view().top));
}

TEST_CASE("folders fold in the list and the event display; the menus duplicate, disable and remove tracks", "[ui]")
{
	Tracks tracks;
	const uint64_t folder = tracks.add({{"type", "folder"}, {"name", "Band"}});
	const uint64_t inside = tracks.add({{"type", "audio"}, {"parent", folder}});
	const uint64_t full = tracks.add({{"type", "audio"}, {"name", "Full"}});
	const uint64_t clip =
		tracks.app
			.call(
				"media.add", {{"path", "/audio/loop.wav"}, {"sampleRate", 48000.0}, {"channels", 2}, {"length", 96000}})
			.at("media")
			.at("id")
			.get<uint64_t>();
	tracks.app.call("audioEvent.add",
		{{"track", full}, {"clip", tracks.app.call("clip.add", {{"media", clip}}).at("clip").at("id")},
			{"position", 0}});
	tracks.rows(3);
	CHECK(tracks.display.laneTracks().size() == 3);

	// The folder's toggle folds it: the track inside goes from the list and the event display.
	tracks.click(row(folder) + " .tree-toggle");
	CHECK(tracks.list.folded(folder));
	REQUIRE(tracks.app.waitUntil([&] { return !elements(tracks.app, row(inside)).at(0).at("visible").get<bool>(); }));
	CHECK(tracks.display.laneTracks() == std::vector<uint64_t>{folder, full});
	tracks.app.keys().run("track.unfoldAll", Json::object(), tracks.app.main(), nullptr);
	CHECK(tracks.display.laneTracks().size() == 3);
	tracks.app.keys().run("track.flipFolding", Json::object(), tracks.app.main(), nullptr);
	CHECK(tracks.list.folded(folder));
	tracks.app.keys().run("track.flipFolding", Json::object(), tracks.app.main(), nullptr);
	CHECK(!tracks.list.folded(folder));

	// The context menu, on a right click, works on the selected tracks.
	const auto menu = [&tracks](uint64_t track, const char* command)
	{
		tracks.rightClick(track);
		tracks.menuOpen();
		tracks.choose(command);
	};
	menu(full, "track.duplicateSelected");
	tracks.rows(4);
	const std::vector<uint64_t> order = tracks.order();
	REQUIRE(order.size() == 4);
	CHECK(order[2] == full);
	CHECK(tracks.track(order[3]).at("name") == "Full");

	menu(full, "track.disableSelected");
	REQUIRE(tracks.app.waitUntil([&] { return tracks.track(full).at("enabled") == false; }));
	REQUIRE(tracks.app.waitUntil([&] { return hasClass(elements(tracks.app, row(full)).at(0), "disabled"); }));
	menu(full, "track.enableSelected");
	REQUIRE(tracks.app.waitUntil([&] { return tracks.track(full).at("enabled") == true; }));

	// Set Record Folder (reference manual p. 343, #3373): in the OS's folder dialog, for the selected audio tracks.
	const test::TempDir takes;
	menu(full, "track.setRecordFolderSelected");
	REQUIRE(tracks.app.waitUntil([&] { return tracks.app.shell().fileDialogs().size() == 1; }));
	CHECK(tracks.app.shell().fileDialogs().begin()->second.kind == ui::FileDialogKind::Folder);
	CHECK(tracks.app.shell().answerFileDialog(tracks.app.shell().fileDialogs().begin()->first, {takes.path()}));
	REQUIRE(tracks.app.waitUntil([&]
		{ return std::filesystem::u8path(tracks.track(full).at("recordFolder").get<std::string>()) == takes.path(); }));
	tracks.app.call("history.undo");
	CHECK(tracks.track(full).at("recordFolder") == "");

	// Remove Empty Tracks leaves the tracks with events, and removes the empty track and with it the folder it leaves
	// empty; Remove Selected Tracks removes the selection, in one undo step.
	menu(full, "track.removeEmpty");
	tracks.rows(2);
	CHECK(tracks.order() == std::vector<uint64_t>{full, order[3]});
	tracks.click(row(full) + " .track-name");
	tracks.click(row(order[3]) + " .track-name", {"ctrl"});
	tracks.app.keys().run("track.removeSelected", Json::object(), tracks.app.main(), nullptr);
	tracks.app.shell().step(std::chrono::milliseconds(0));
	tracks.click("#remove-tracks"); // they aren't empty: the warning asks first
	tracks.rows(0);
	tracks.app.call("history.undo");
	tracks.rows(2);
}

// The engine answers whenever it gets to it, which on a busy machine is many steps later (#702).
TEST_CASE("the track list's context menu follows the selection and stands the rows changing behind it", "[ui]")
{
	Tracks tracks;
	const uint64_t kept = tracks.add({{"type", "audio"}, {"name", "Kept"}});
	const uint64_t gone = tracks.add({{"type", "audio"}, {"name", "Gone"}});
	tracks.rows(2);
	const std::string command = "track.duplicateSelected";
	const auto duplicate = [&tracks, &command]
	{ tracks.app.ui().click(std::nullopt, {menuItem(command), 0, std::nullopt}, ui::MouseButton::Left, 1, {}); };
	const auto answered = [&tracks]
	{
		tracks.app.call("engine.version"); // after what the UI sent
		tracks.app.shell().step(std::chrono::milliseconds(0));
	};
	const auto names = [&tracks]
	{
		std::vector<std::string> all;
		const Json project = tracks.app.call("project.get");
		for (const Json& track : project.at("tracks"))
			all.push_back(track.at("name").get<std::string>());
		return all;
	};

	// The menu opens with the right click, and its items follow the selection at once, without a step of the shell
	// in between: a script's click on an item right after the right click runs it (#1069).
	tracks.rightClick(kept);
	CHECK(elements(tracks.app, "#track-list-menu").at(0).at("visible").get<bool>());
	CHECK(!tracks.itemDisabled(command));
	duplicate();
	tracks.rows(3);
	CHECK(names() == std::vector<std::string>{"Kept", "Kept", "Gone"});

	// The track goes while its menu is open and the list doesn't know yet: the engine refuses, and nothing changes.
	tracks.rightClick(gone);
	tracks.app.call("track.remove", {{"track", gone}});
	REQUIRE(!tracks.itemDisabled(command));
	duplicate();
	tracks.rows(2);
	CHECK(names() == std::vector<std::string>{"Kept", "Kept"});
	CHECK(tracks.list.selection().empty());

	// The rows are built again behind the open menu: the selection stays, and the command works on it.
	tracks.rightClick(kept);
	const uint64_t added = tracks.add({{"type", "midi"}, {"name", "Added"}});
	tracks.rows(3);
	tracks.menuOpen();
	tracks.choose(command);
	tracks.rows(4);
	CHECK(names() == std::vector<std::string>{"Kept", "Kept", "Kept", "Added"});

	// So too when they are built again without the selected track: the item goes grey, and its click does nothing.
	tracks.rightClick(added);
	tracks.app.call("track.remove", {{"track", added}});
	tracks.rows(3);
	tracks.menuOpen();
	CHECK(tracks.list.selection().empty());
	REQUIRE(tracks.app.waitUntil([&] { return tracks.itemDisabled(command); }));
	duplicate();
	answered();
	CHECK(names() == std::vector<std::string>{"Kept", "Kept", "Kept"});
}

// The menu bar's items for selected tracks, as the DOM that MCP's UI tools read has them (#1120).
TEST_CASE("the main menu's items follow what a key or a click changed without a step of the shell", "[ui]")
{
	Tracks tracks;
	const uint64_t a = tracks.add({{"type", "audio"}, {"name", "A"}});
	const uint64_t b = tracks.add({{"type", "audio"}, {"name", "B"}});
	tracks.rows(2);
	tracks.app.shell().step(std::chrono::milliseconds(0));
	const std::string item = "#project-menu menuitem[command=\"track.duplicateSelected\"]";
	const auto disabled = [&tracks, &item]
	{ return elements(tracks.app, item).at(0).at("attributes").contains("disabled"); };
	REQUIRE(tracks.list.selection().empty());
	REQUIRE(disabled());

	// A key that selects a track on its press: the items follow at once, before the key is released (#1173), and stay
	// so after its release.
	tracks.app.ui().key(std::nullopt, "Down", ui::KeyAction::Down);
	REQUIRE(tracks.list.selection().size() == 1);
	CHECK(!disabled());
	tracks.app.ui().key(std::nullopt, "Down", ui::KeyAction::Up);
	CHECK(!disabled());

	// A click selects its row in the click's default action, after the mouse button is released and after every
	// listener of the click ran: the items follow it at once.
	tracks.app.ui().click(std::nullopt, {row(b) + " .track-name", 0, std::nullopt}, ui::MouseButton::Left, 1, {});
	REQUIRE(tracks.list.selection() == std::vector<uint64_t>{b});
	CHECK(!disabled());
	tracks.app.ui().click(std::nullopt, {row(b) + " .track-name", 0, std::nullopt}, ui::MouseButton::Left, 1, {"ctrl"});
	REQUIRE(tracks.list.selection().empty());
	CHECK(disabled());
	tracks.app.ui().click(std::nullopt, {row(a) + " .track-name", 0, std::nullopt}, ui::MouseButton::Left, 1, {});
	REQUIRE(tracks.list.selection() == std::vector<uint64_t>{a});
	CHECK(!disabled());
}

// What a click's own listeners change (#1120): the toolbar's tool buttons drop the selection range through the event
// display's listener on the document, and send no change event.
TEST_CASE("the main menu's range items follow a tool button's click without a step of the shell", "[ui]")
{
	Tracks tracks;
	const uint64_t a = tracks.add({{"type", "audio"}, {"name", "A"}});
	tracks.rows(1);
	const std::string item = "#edit-menu menuitem[command=\"edit.cutTime\"]";
	const auto disabled = [&tracks, &item]
	{ return elements(tracks.app, item).at(0).at("attributes").contains("disabled"); };
	tracks.display.setTool(ui::Tool::RangeSelection);
	tracks.display.setRange(ui::RangeSelection{0, 48000, {a}});
	tracks.app.shell().step(std::chrono::milliseconds(0));
	REQUIRE(tracks.display.range().has_value());
	REQUIRE(!disabled());

	// The tool button takes the range away; the item is disabled right after the click, not at the next step.
	tracks.app.ui().click(
		std::nullopt, {"button[tool=objectSelection]", 0, std::nullopt}, ui::MouseButton::Left, 1, {});
	REQUIRE(!tracks.display.range().has_value());
	CHECK(disabled());
}

TEST_CASE("track heights and folded folders are the project's: saved with it, not taken into another one", "[ui]")
{
	Tracks tracks;
	const auto addTracks = [&tracks]
	{
		const uint64_t folder = tracks.add({{"type", "folder"}});
		return std::vector<uint64_t>{
			folder, tracks.add({{"type", "audio"}, {"parent", folder}}), tracks.add({{"type", "audio"}})};
	};
	const std::vector<uint64_t> ids = addTracks();
	const uint64_t folder = ids[0];
	const uint64_t audio = ids[2];
	tracks.rows(3);

	// A drag of the audio track's lower edge, the folder's toggle and a click on the audio track's name.
	const Json box = tracks.box(row(audio));
	const int bottom = box.at("y").get<int>() + box.at("height").get<int>() - 2;
	const int x = box.at("x").get<int>() + 40;
	tracks.app.ui().drag(std::nullopt, {"", 0, ui::Point{x, bottom}}, {"", 0, ui::Point{x, bottom + 20}});
	tracks.click(row(folder) + " .tree-toggle");
	tracks.click(row(audio) + " .track-name");
	const Json saved = {{"heights", {{{"track", audio}, {"height", ui::g_trackHeight + 20.0}}}}, {"folded", {folder}}};
	REQUIRE(tracks.app.waitUntil([&] { return tracks.app.call("trackLayout.get") == saved; }));
	const test::TempDir dir;
	const std::string file = (dir.path() / "layout.dawproject").u8string();
	tracks.app.call("project.save", {{"path", file}});

	// A new project's tracks with the same ids start with the default height, unfolded and not selected.
	const auto fresh = [&tracks, folder, audio]
	{
		return tracks.display.trackHeight(audio) == Approx(ui::g_trackHeight) && !tracks.list.folded(folder) &&
			tracks.list.selection().empty() && tracks.display.laneTracks().size() == 3;
	};
	tracks.app.call("project.new");
	tracks.rows(0);
	REQUIRE(addTracks() == ids);
	tracks.rows(3);
	REQUIRE(tracks.app.waitUntil(fresh));

	// Loading the project brings its heights and folded folders back, but not a selection, and not the heights the
	// project before had for tracks the file has none for.
	tracks.app.call("trackLayout.set", {{"heights", {{{"track", folder}, {"height", 100.0}}}}});
	REQUIRE(tracks.app.waitUntil([&] { return tracks.display.trackHeight(folder) == Approx(100.0); }));
	tracks.click(row(audio) + " .track-name");
	REQUIRE(tracks.list.selection() == std::vector<uint64_t>{audio});
	tracks.app.call("project.load", {{"path", file}});
	REQUIRE(tracks.app.waitUntil(
		[&]
		{
			return tracks.display.trackHeight(audio) == Approx(ui::g_trackHeight + 20.0) &&
				tracks.display.trackHeight(folder) == Approx(ui::g_trackHeight) && tracks.list.folded(folder) &&
				tracks.list.selection().empty() && tracks.display.laneTracks() == std::vector<uint64_t>{folder, audio};
		}));
	tracks.app.shell().step(std::chrono::milliseconds(0));
	CHECK(tracks.box(row(audio)).at("height").get<int>() == static_cast<int>(ui::g_trackHeight) + 20);
}

// #991: trackLayout.set advances the project's revision, so the list sends only changes, and only those of the
// tracks it changed.
TEST_CASE("the track list sends the engine only the track heights and folded folders that change", "[ui]")
{
	Tracks tracks;
	std::mutex mutex;
	int changes = 0;
	const engine::Listener listener(tracks.app.engine(),
		[&](const engine::Event& event)
		{
			const std::scoped_lock lock(mutex);
			if (event.name == "trackLayout.changed")
				++changes;
		});
	const uint64_t folder = tracks.add({{"type", "folder"}});
	const uint64_t inside = tracks.add({{"type", "audio"}, {"parent", folder}});
	const uint64_t second = tracks.add({{"type", "folder"}});
	const uint64_t insideSecond = tracks.add({{"type", "audio"}, {"parent", second}});
	const uint64_t audio = tracks.add({{"type", "audio"}});
	const uint64_t other = tracks.add({{"type", "audio"}});
	tracks.rows(6);
	const test::TempDir dir;
	tracks.app.call("project.save", {{"path", (dir.path() / "layout.dawproject").u8string()}});
	const auto revision = tracks.app.call("project.revision").at("revision").get<uint64_t>();
	const auto sets = [&tracks]
	{
		const Json log = tracks.app.call("engine.commandLog").at("commands");
		return static_cast<size_t>(std::count_if(
			log.begin(), log.end(), [](const Json& each) { return each.at("command") == "trackLayout.set"; }));
	};

	// A press on the audio track's lower edge without a drag, and Unfold Tracks with nothing folded, send nothing.
	const auto edge = [&tracks, audio]
	{
		const Json box = tracks.box(row(audio));
		return ui::Point{box.at("x").get<int>() + 40, box.at("y").get<int>() + box.at("height").get<int>() - 2};
	};
	const ui::Point at = edge();
	tracks.app.ui().press(std::nullopt, {"", 0, at}, ui::MouseButton::Left);
	tracks.app.ui().release(std::nullopt, {"", 0, at}, ui::MouseButton::Left);
	tracks.app.keys().run("track.unfoldAll", Json::object(), tracks.app.main(), nullptr);
	CHECK(sets() == 0);

	// Toggle Folding with both folders selected folds them with one set, which comes after whatever they sent.
	tracks.click(row(folder) + " .track-name");
	tracks.click(row(second) + " .track-name", {"ctrl"});
	REQUIRE(tracks.list.selection() == std::vector<uint64_t>{folder, second});
	tracks.app.keys().run("track.toggleFolding", Json::object(), tracks.app.main(), nullptr);
	REQUIRE(
		tracks.app.waitUntil([&] { return tracks.app.call("trackLayout.get").at("folded") == Json{folder, second}; }));
	CHECK(tracks.app.call("project.revision").at("revision").get<uint64_t>() == revision + 1);
	CHECK(sets() == 1);
	{
		const std::scoped_lock lock(mutex);
		CHECK(changes == 1);
	}
	REQUIRE(tracks.app.waitUntil([&] { return tracks.display.laneTracks().size() == 4; }));
	tracks.app.shell().step(std::chrono::milliseconds(0));
	const auto press = [&tracks](ui::Point at)
	{ tracks.app.ui().press(std::nullopt, {"", 0, at}, ui::MouseButton::Left); };
	const auto move = [&tracks](ui::Point to) { tracks.app.ui().move(std::nullopt, {"", 0, to}); };
	const auto release = [&tracks](ui::Point at)
	{ tracks.app.ui().release(std::nullopt, {"", 0, at}, ui::MouseButton::Left); };

	// A press that moves only sideways, here on a track whose in-place editor makes it higher than its own height,
	// and Fold Tracks with both folded send nothing either, and a drag from the same point (which shows that it is on
	// the edge) sends the audio track's height, not the other track's, which only the list has (and another client
	// may have removed meanwhile).
	tracks.display.setInPlaceTracks({audio});
	tracks.app.shell().step(std::chrono::milliseconds(0));
	const ui::Point tall = edge();
	press(tall);
	move({tall.x + 30, tall.y});
	release({tall.x + 30, tall.y});
	CHECK(tracks.display.ownHeight(audio) == Approx(ui::g_trackHeight));
	tracks.display.setInPlaceTracks({});
	tracks.app.shell().step(std::chrono::milliseconds(0));
	const ui::Point from = edge();
	press(from);
	move({from.x + 30, from.y});
	release({from.x + 30, from.y});
	tracks.app.keys().run("track.foldAll", Json::object(), tracks.app.main(), nullptr);
	CHECK(sets() == 1);
	tracks.display.setTrackHeight(other, 100.0);
	tracks.app.ui().drag(std::nullopt, {"", 0, from}, {"", 0, ui::Point{from.x, from.y + 20}});
	const auto heights = [&tracks]() { return tracks.app.call("trackLayout.get").at("heights"); };
	const auto height = [](uint64_t track, double dp) { return Json{{"track", track}, {"height", dp}}; };
	REQUIRE(tracks.app.waitUntil([&] { return heights() == Json::array({height(audio, ui::g_trackHeight + 20.0)}); }));
	CHECK(sets() == 2);
	CHECK(tracks.app.call("project.revision").at("revision").get<uint64_t>() == revision + 2);
	{
		const std::scoped_lock lock(mutex);
		CHECK(changes == 2);
	}

	// Heights another client sets during a drag stay: the drag keeps its track's height when they come and sends
	// only that.
	tracks.app.shell().step(std::chrono::milliseconds(0));
	ui::Point lower = edge();
	press(lower);
	move({lower.x, lower.y + 20});
	tracks.app.call("trackLayout.set", {{"heights", {height(other, 120.0)}}});
	REQUIRE(tracks.app.waitUntil([&] { return tracks.display.ownHeight(other) == Approx(120.0); }));
	CHECK(tracks.display.ownHeight(audio) == Approx(ui::g_trackHeight + 40.0));
	tracks.app.call("trackLayout.set", {{"heights", {height(other, 150.0)}}});
	release({lower.x, lower.y + 20});
	REQUIRE(tracks.app.waitUntil(
		[&] { return heights() == Json{height(audio, ui::g_trackHeight + 40.0), height(other, 150.0)}; }));
	CHECK(sets() == 5);

	// With Ctrl it sends every track's height (reference manual p. 217: all tracks), also those of the tracks inside
	// the folded folders and those the track visibility hides (#1131).
	tracks.app.call("trackVisibility.set", {{"hidden", {other}}});
	REQUIRE(tracks.app.waitUntil(
		[&]
		{
			const std::vector<uint64_t> lanes = tracks.display.laneTracks();
			return std::find(lanes.begin(), lanes.end(), other) == lanes.end() &&
				hasClass(elements(tracks.app, row(other)).at(0), "filtered");
		}));
	tracks.app.shell().step(std::chrono::milliseconds(0));
	lower = edge();
	tracks.app.ui().drag(std::nullopt, {"", 0, lower}, {"", 0, ui::Point{lower.x, lower.y + 10}}, {"ctrl"});
	const double all = ui::g_trackHeight + 50.0;
	REQUIRE(tracks.app.waitUntil(
		[&]
		{
			return heights() ==
				Json{height(folder, all), height(inside, all), height(second, all), height(insideSecond, all),
					height(audio, all), height(other, all)};
		}));
	CHECK(tracks.display.ownHeight(inside) == Approx(all));
	CHECK(tracks.display.ownHeight(other) == Approx(all));
	CHECK(sets() == 6);

	// A drag that loading a project interrupts sends nothing to the loaded project, whose tracks have the same ids.
	tracks.app.shell().step(std::chrono::milliseconds(0));
	lower = edge();
	press(lower);
	move({lower.x, lower.y + 20});
	tracks.app.call("project.load", {{"path", (dir.path() / "layout.dawproject").u8string()}});
	REQUIRE(tracks.app.waitUntil(
		[&] { return !tracks.list.folded(folder) && tracks.display.ownHeight(audio) == Approx(ui::g_trackHeight); }));
	release({lower.x, lower.y + 20});
	const size_t beforeFoldAll = sets();
	tracks.app.keys().run("track.foldAll", Json::object(), tracks.app.main(), nullptr);
	REQUIRE(
		tracks.app.waitUntil([&] { return tracks.app.call("trackLayout.get").at("folded") == Json{folder, second}; }));
	CHECK(sets() == beforeFoldAll + 1); // only Fold Tracks, not the interrupted drag
	CHECK(heights() == Json::array());
}

namespace
{
	Json layoutHeight(uint64_t track, double dp)
	{
		return {{"track", track}, {"height", dp}};
	}

	// Three audio tracks and height drags by hand on their lower edges (#1131).
	struct HeightDrag
	{
		HeightDrag()
			: audio(tracks.add({{"type", "audio"}})), other(tracks.add({{"type", "audio"}})),
			  third(tracks.add({{"type", "audio"}}))
		{
			tracks.rows(3);
		}

		// The point on the track's lower edge; steps the shell first, which lays the rows out.
		ui::Point edge(uint64_t track)
		{
			tracks.app.shell().step(std::chrono::milliseconds(0));
			const Json box = tracks.box(row(track));
			return {box.at("x").get<int>() + 40, box.at("y").get<int>() + box.at("height").get<int>() - 2};
		}

		void press(ui::Point at, const std::vector<std::string>& modifiers = {})
		{
			tracks.app.ui().press(std::nullopt, {"", 0, at}, ui::MouseButton::Left, modifiers);
		}

		void move(ui::Point to, const std::vector<std::string>& modifiers = {})
		{
			tracks.app.ui().move(std::nullopt, {"", 0, to}, modifiers);
		}

		void release(ui::Point at) { tracks.app.ui().release(std::nullopt, {"", 0, at}, ui::MouseButton::Left); }

		double shown(uint64_t track) const { return tracks.display.ownHeight(track); }
		Json heights() { return tracks.app.call("trackLayout.get").at("heights"); }
		uint64_t revision() { return tracks.app.call("project.revision").at("revision").get<uint64_t>(); }
		size_t layoutSets()
		{
			const Json log = tracks.app.call("engine.commandLog").at("commands");
			return static_cast<size_t>(std::count_if(
				log.begin(), log.end(), [](const Json& each) { return each.at("command") == "trackLayout.set"; }));
		}

		Tracks tracks;
		uint64_t audio;
		uint64_t other;
		uint64_t third;
	};
}

// #1131: a drag that ends at the height it started with sends nothing, unless another client gave the track another
// height meanwhile: the release compares with the heights the engine has.
TEST_CASE("a height drag compares its end with the heights the engine has, also those that came during it", "[ui]")
{
	HeightDrag drag;
	const uint64_t revision = drag.revision();
	const size_t sets = drag.layoutSets();
	const ui::Point at = drag.edge(drag.audio);

	// Back where it started: nothing to send.
	drag.press(at);
	drag.move({at.x, at.y + 20});
	CHECK(drag.shown(drag.audio) == Approx(ui::g_trackHeight + 20.0));
	drag.move(at);
	drag.release(at);
	CHECK(drag.shown(drag.audio) == Approx(ui::g_trackHeight));
	CHECK(drag.revision() == revision);
	CHECK(drag.heights() == Json::array());
	CHECK(drag.layoutSets() == sets);

	// Another client sets the track's height during the drag, which the drag keeps; another track's it takes at once,
	// which shows that the change has come. Ending at the height it started with is a change then.
	drag.press(at);
	drag.move({at.x, at.y + 20});
	drag.tracks.app.call(
		"trackLayout.set", {{"heights", {layoutHeight(drag.audio, 100.0), layoutHeight(drag.other, 120.0)}}});
	REQUIRE(drag.tracks.app.waitUntil([&] { return drag.shown(drag.other) == Approx(120.0); }));
	CHECK(drag.shown(drag.audio) == Approx(ui::g_trackHeight + 20.0));
	drag.move(at);
	drag.release(at);
	REQUIRE(drag.tracks.app.waitUntil(
		[&]
		{
			return drag.heights() == Json{layoutHeight(drag.audio, ui::g_trackHeight), layoutHeight(drag.other, 120.0)};
		}));
	CHECK(drag.shown(drag.audio) == Approx(ui::g_trackHeight));
}

// #1131: the limits keep a drag at the height the track has, which is nothing to send.
TEST_CASE("a height drag that stays at the smallest or the largest height sends nothing", "[ui]")
{
	HeightDrag drag;
	drag.tracks.app.call("trackLayout.set",
		{{"heights",
			{layoutHeight(drag.audio, engine::g_minTrackHeight), layoutHeight(drag.other, engine::g_maxTrackHeight)}}});
	REQUIRE(drag.tracks.app.waitUntil([&] { return drag.shown(drag.other) == Approx(engine::g_maxTrackHeight); }));
	const uint64_t revision = drag.revision();
	const size_t sets = drag.layoutSets();

	// The smallest: down shows that the press is on the edge, and up again goes past the limit to where it started.
	const ui::Point small = drag.edge(drag.audio);
	drag.press(small);
	drag.move({small.x, small.y + 30});
	REQUIRE(drag.shown(drag.audio) == Approx(engine::g_minTrackHeight + 30.0));
	drag.move({small.x, small.y - 15});
	CHECK(drag.shown(drag.audio) == Approx(engine::g_minTrackHeight));
	drag.release({small.x, small.y - 15});

	// The largest, whose lower edge the display scrolls to, the other way round.
	drag.tracks.display.scrollVertically(engine::g_minTrackHeight + 100.0);
	const ui::Point large = drag.edge(drag.other);
	drag.press(large);
	drag.move({large.x, large.y - 30});
	REQUIRE(drag.shown(drag.other) == Approx(engine::g_maxTrackHeight - 30.0));
	drag.move({large.x, large.y + 15});
	CHECK(drag.shown(drag.other) == Approx(engine::g_maxTrackHeight));
	drag.release({large.x, large.y + 15});
	CHECK(drag.revision() == revision);
	CHECK(drag.layoutSets() == sets);
	CHECK(drag.heights() ==
		Json{layoutHeight(drag.audio, engine::g_minTrackHeight), layoutHeight(drag.other, engine::g_maxTrackHeight)});
}

// #1131: a release that doesn't reach the list's document leaves the drag under way; the next press ends it, with the
// heights it changed, and the heights from the engine are no longer held back.
TEST_CASE("a height drag whose release never came ends with the next press", "[ui]")
{
	HeightDrag drag;
	const ui::Point at = drag.edge(drag.audio);
	drag.press(at);
	drag.move({at.x, at.y + 20});
	drag.press({at.x, at.y + 20}); // on the lower edge again, where the drag left the mouse
	drag.release({at.x, at.y + 20});
	REQUIRE(drag.tracks.app.waitUntil(
		[&] { return drag.heights() == Json::array({layoutHeight(drag.audio, ui::g_trackHeight + 20.0)}); }));
	drag.tracks.app.call("trackLayout.set", {{"heights", {layoutHeight(drag.audio, 100.0)}}});
	REQUIRE(drag.tracks.app.waitUntil([&] { return drag.shown(drag.audio) == Approx(100.0); }));

	// The same when the next press is on a track's name, not on a lower edge: the stale set of tracks held its heights
	// back until then.
	drag.tracks.app.shell().step(std::chrono::milliseconds(0));
	const ui::Point again = drag.edge(drag.audio);
	drag.press(again);
	drag.move({again.x, again.y + 20});
	drag.tracks.click(row(drag.other) + " .track-name");
	drag.tracks.app.call("trackLayout.set", {{"heights", {layoutHeight(drag.audio, 150.0)}}});
	REQUIRE(drag.tracks.app.waitUntil([&] { return drag.shown(drag.audio) == Approx(150.0); }));
}

// #1258: a release that the list doesn't hear, as when it goes up in another window, leaves RmlUi with :active
// cleared; the next move ends the drag, sending the heights it changed, instead of resizing until the next press.
TEST_CASE("a height drag whose release was lost ends when the list learns that the button is up", "[ui]")
{
	HeightDrag drag;
	Rml::Context& context = drag.tracks.app.main().context();
	const ui::Point at = drag.edge(drag.audio);

	drag.press(at);
	drag.move({at.x, at.y + 20});
	CHECK(drag.shown(drag.audio) == Approx(ui::g_trackHeight + 20.0));
	context.ProcessMouseLeave();
	context.ProcessMouseButtonUp(0, 0);
	drag.tracks.app.main().releaseButton(0); // let go of the automation's button too
	drag.move({at.x, at.y + 30});
	REQUIRE(drag.tracks.app.waitUntil(
		[&] { return drag.heights() == Json::array({layoutHeight(drag.audio, ui::g_trackHeight + 20.0)}); }));
	CHECK(drag.shown(drag.audio) == Approx(ui::g_trackHeight + 20.0));

	// The next press can be in the event display: moving there ends the drag first, so the press doesn't resize the
	// track.
	drag.tracks.app.shell().step(std::chrono::milliseconds(0));
	const ui::Point again = drag.edge(drag.audio);
	drag.press(again);
	drag.move({again.x, again.y + 20});
	CHECK(drag.shown(drag.audio) == Approx(ui::g_trackHeight + 40.0));
	context.ProcessMouseLeave();
	context.ProcessMouseButtonUp(0, 0);
	drag.tracks.app.main().releaseButton(0);
	const Json display = drag.tracks.box("#event-display");
	const ui::Point elsewhere{display.at("x").get<int>() + 20, display.at("y").get<int>() + 20};
	drag.tracks.app.ui().press(std::nullopt, {"", 0, elsewhere}, ui::MouseButton::Left);
	drag.tracks.app.ui().release(std::nullopt, {"", 0, elsewhere}, ui::MouseButton::Left);
	REQUIRE(drag.tracks.app.waitUntil(
		[&] { return drag.heights() == Json::array({layoutHeight(drag.audio, ui::g_trackHeight + 40.0)}); }));
	CHECK(drag.shown(drag.audio) == Approx(ui::g_trackHeight + 40.0));
}

// #1258: a failed set's trackLayout.get that arrives while the next height drag is under way keeps the drag's
// heights and replaces the engine heights the release compares with.
TEST_CASE("a failed set's layout read during the next height drag keeps the drag's heights", "[ui]")
{
	test::CommandHolds holds; // declared before the app: its engine's command thread waits in hold()
	HeightDrag drag;
	const test::ReleaseHolds releaseHolds{holds};
	drag.tracks.app.engine().registerCommand(
		{"test.hold", 1, "Waits for the test to release it.", engine::CommandInfo{}.parameters, Json::object(), false},
		[&holds](engine::CommandContext&) { return holds.hold(); });
	engine::Client holder(drag.tracks.app.engine(), "holder");
	ui::EngineBinding& binding = drag.tracks.app.appUi().binding();

	// The engine has a height for the audio track alone.
	drag.tracks.app.call("trackLayout.set", {{"heights", {layoutHeight(drag.audio, 60.0)}}});
	REQUIRE(drag.tracks.app.waitUntil([&] { return drag.shown(drag.audio) == Approx(60.0); }));

	// A Ctrl drag that includes a folder another client removes before the release sends a set that fails.
	const uint64_t folder = drag.tracks.add({{"type", "folder"}});
	drag.tracks.rows(4);
	const ui::Point at = drag.edge(drag.audio);
	drag.press(at, {"ctrl"});
	drag.move({at.x, at.y + 20}, {"ctrl"});
	CHECK(drag.shown(drag.audio) == Approx(80.0));
	drag.tracks.app.call("track.remove", {{"track", folder}});
	drag.release({at.x, at.y + 20});
	holder.send("test.hold");
	REQUIRE(holds.waitEntered(1));
	REQUIRE(drag.tracks.app.waitUntil([&] { return binding.waiting("trackLayout.get") != 0; }));

	// While that read waits, the other track is dragged from 80 down to its default height.
	const ui::Point second = drag.edge(drag.other);
	drag.press(second);
	drag.move({second.x, second.y + 20});
	CHECK(drag.shown(drag.other) == Approx(100.0));
	holds.release(1);
	REQUIRE(drag.tracks.app.waitUntil([&] { return drag.shown(drag.audio) == Approx(60.0); }));
	CHECK(drag.shown(drag.other) == Approx(100.0)); // the drag keeps its own height
	drag.move({second.x, second.y - 40});
	CHECK(drag.shown(drag.other) == Approx(ui::g_trackHeight));
	const size_t sets = drag.layoutSets();
	drag.release({second.x, second.y - 40});
	drag.tracks.app.shell().step(std::chrono::milliseconds(0));
	CHECK(drag.layoutSets() == sets); // the release compares with the engine's heights, not the old drag's
	CHECK(drag.heights() == Json::array({layoutHeight(drag.audio, 60.0)}));
}

// #1131: a set that fails, here because another client removed a track that the list doesn't know of yet, changes
// nothing in the project; the list shows the project's heights and folded folders again.
TEST_CASE("the track list shows the engine's heights and folded folders again when a set fails", "[ui]")
{
	HeightDrag drag;
	const ui::Point at = drag.edge(drag.audio);
	drag.press(at, {"ctrl"});
	drag.move({at.x, at.y + 20}, {"ctrl"});
	CHECK(drag.shown(drag.third) == Approx(ui::g_trackHeight + 20.0));
	drag.tracks.app.call("track.remove", {{"track", drag.third}}); // the list hears of it after the release
	// Released where the drag left the mouse, so that it ends with heights the engine has not got: the set is sent and
	// fails.
	drag.release({at.x, at.y + 20});
	CHECK(drag.shown(drag.audio) == Approx(ui::g_trackHeight + 20.0));
	REQUIRE(drag.tracks.app.waitUntil(
		[&]
		{
			return drag.shown(drag.audio) == Approx(ui::g_trackHeight) &&
				drag.shown(drag.other) == Approx(ui::g_trackHeight);
		}));
	CHECK(drag.heights() == Json::array());

	// The same for a folded folder that was removed.
	drag.tracks.rows(2);
	const uint64_t folder = drag.tracks.add({{"type", "folder"}});
	drag.tracks.rows(3);
	drag.tracks.app.call("track.remove", {{"track", folder}});
	drag.tracks.list.setFolded(folder, true);
	REQUIRE(drag.tracks.app.waitUntil([&] { return !drag.tracks.list.folded(folder); }));
	CHECK(drag.tracks.app.call("trackLayout.get").at("folded") == Json::array());
}

// #1131: the engine keeps a removed folder's fold state for undo, and the list has to show it when the folder comes
// back, whatever the list did meanwhile.
TEST_CASE("a folded folder that undo brings back is folded in the list", "[ui]")
{
	Tracks tracks;
	const uint64_t folder = tracks.add({{"type", "folder"}});
	const uint64_t inside = tracks.add({{"type", "audio"}, {"parent", folder}});
	const uint64_t other = tracks.add({{"type", "audio"}});
	tracks.rows(3);
	tracks.click(row(folder) + " .tree-toggle");
	REQUIRE(tracks.app.waitUntil([&] { return tracks.app.call("trackLayout.get").at("folded") == Json{folder}; }));
	REQUIRE(tracks.app.waitUntil([&] { return tracks.display.laneTracks() == std::vector<uint64_t>{folder, other}; }));

	// Remove the folder (and the track inside) and choose Unfold Tracks, which sends nothing with the folder gone.
	tracks.app.call("track.remove", {{"track", folder}});
	tracks.rows(1);
	tracks.app.keys().run("track.unfoldAll", Json::object(), tracks.app.main(), nullptr);
	REQUIRE(tracks.app.waitUntil([&] { return !tracks.list.folded(folder); }));
	tracks.app.call("history.undo");
	tracks.rows(3);
	REQUIRE(tracks.app.waitUntil([&] { return tracks.list.folded(folder); }));
	CHECK(tracks.app.call("trackLayout.get").at("folded") == Json{folder});
	CHECK(tracks.display.laneTracks() == std::vector<uint64_t>{folder, other});
	CHECK(tracks.order() == std::vector<uint64_t>{folder, inside, other});

	// A track's height that changes while the folder is gone makes the list take the engine's layout, which leaves the
	// folder out: undo brings it back folded just the same.
	tracks.app.call("history.redo");
	tracks.rows(1);
	tracks.app.call("trackLayout.set", {{"heights", {{{"track", other}, {"height", 70.0}}}}});
	REQUIRE(tracks.app.waitUntil([&] { return tracks.display.ownHeight(other) == Approx(70.0); }));
	tracks.app.call("history.undo");
	tracks.rows(3);
	REQUIRE(tracks.app.waitUntil([&] { return tracks.list.folded(folder); }));
	CHECK(tracks.display.ownHeight(other) == Approx(70.0));
	CHECK(tracks.display.laneTracks() == std::vector<uint64_t>{folder, other});
}

TEST_CASE("Remove Empty Tracks keeps an instrument track without parts that a MIDI track plays", "[ui]")
{
	Tracks tracks;
	const uint64_t instrument = tracks.add({{"type", "instrument"}});
	const Json synth = tracks.track(instrument).at("channel");
	const uint64_t midi = tracks.add({{"type", "midi"}, {"output", synth}});
	tracks.app.call("midiPart.add", {{"track", midi}, {"position", 0}, {"length", 1000}});
	tracks.add({{"type", "audio"}}); // empty, goes
	tracks.rows(3);

	tracks.app.keys().run("track.removeEmpty", Json::object(), tracks.app.main(), nullptr);
	REQUIRE(tracks.app.waitUntil([&] { return tracks.order() == std::vector<uint64_t>{instrument, midi}; }));
	CHECK(tracks.channel(midi).at("output") == synth);
}

TEST_CASE("Remove Empty Tracks also removes what only the empty tracks played into or filled, in one undo step", "[ui]")
{
	Tracks tracks;
	const uint64_t instrument = tracks.add({{"type", "instrument"}});
	const Json synth = tracks.track(instrument).at("channel");
	const uint64_t midi = tracks.add({{"type", "midi"}, {"output", synth}});
	const uint64_t folder = tracks.add({{"type", "folder"}, {"groupChannel", true}});
	const Json group = tracks.track(folder).at("channel");
	const uint64_t audio = tracks.add({{"type", "audio"}, {"parent", folder}});
	REQUIRE(tracks.channel(audio).at("output") == group);
	tracks.rows(4);

	tracks.app.keys().run("track.removeEmpty", Json::object(), tracks.app.main(), nullptr);
	tracks.rows(0);
	CHECK(tracks.order().empty());

	tracks.app.call("history.undo");
	tracks.rows(4);
	CHECK(tracks.order() == std::vector<uint64_t>{instrument, midi, folder, audio});
	CHECK(tracks.channel(midi).at("output") == synth);
	CHECK(tracks.channel(audio).at("output") == group);
}

TEST_CASE(
	"Remove Empty Tracks keeps a folder that a track outside it plays into and removes nested empty folders", "[ui]")
{
	Tracks tracks;
	const uint64_t folder = tracks.add({{"type", "folder"}, {"groupChannel", true}});
	tracks.add({{"type", "audio"}, {"parent", folder}}); // empty, goes
	const uint64_t full = tracks.add({{"type", "instrument"}, {"output", tracks.track(folder).at("channel")}});
	tracks.app.call("midiPart.add", {{"track", full}, {"position", 0}, {"length", 1000}});
	const uint64_t outer = tracks.add({{"type", "folder"}});
	const uint64_t inner = tracks.add({{"type", "folder"}, {"parent", outer}});
	tracks.add({{"type", "midi"}, {"parent", inner}});
	// A group track stays, even when only an empty track plays through it.
	const uint64_t group = tracks.add({{"type", "group"}});
	tracks.add({{"type", "audio"}, {"output", tracks.track(group).at("channel")}}); // empty, goes
	tracks.rows(8);

	tracks.app.keys().run("track.removeEmpty", Json::object(), tracks.app.main(), nullptr);
	REQUIRE(tracks.app.waitUntil([&] { return tracks.order() == std::vector<uint64_t>{folder, full, group}; }));
	tracks.app.call("history.undo");
	tracks.rows(8);
	CHECK(tracks.track(inner).at("parent") == outer);
}

TEST_CASE("Remove Empty Tracks keeps a folder and a folder nested in it while a track inside holds a part", "[ui]")
{
	Tracks tracks;
	const uint64_t outer = tracks.add({{"type", "folder"}});
	const uint64_t outerFull = tracks.add({{"type", "instrument"}, {"parent", outer}});
	tracks.app.call("midiPart.add", {{"track", outerFull}, {"position", 0}, {"length", 1000}});
	tracks.add({{"type", "audio"}, {"parent", outer}}); // empty, goes
	const uint64_t inner = tracks.add({{"type", "folder"}, {"parent", outer}});
	const uint64_t innerFull = tracks.add({{"type", "audio"}, {"parent", inner}});
	tracks.app.call("audioPart.add", {{"track", innerFull}, {"position", 0}, {"length", 1000}});
	tracks.add({{"type", "midi"}, {"parent", inner}}); // empty, goes
	tracks.rows(6);

	tracks.app.keys().run("track.removeEmpty", Json::object(), tracks.app.main(), nullptr);
	tracks.rows(4);
	CHECK(tracks.order() == std::vector<uint64_t>{outer, outerFull, inner, innerFull});
	CHECK(tracks.track(inner).at("parent") == outer);
	CHECK(tracks.track(innerFull).at("parent") == inner);
	tracks.app.call("history.undo");
	tracks.rows(6);
}

TEST_CASE(
	"the tempo and signature tracks stay through Remove Empty Tracks, and out of new folders and duplicates", "[ui]")
{
	Tracks tracks;
	const uint64_t tempo = tracks.add({{"type", "tempo"}});
	const uint64_t signature = tracks.add({{"type", "signature"}});
	const uint64_t audio = tracks.add({{"type", "audio"}});
	tracks.rows(3);

	// Remove Empty Tracks removes the empty audio track, not the tempo and signature tracks.
	tracks.app.keys().run("track.removeEmpty", Json::object(), tracks.app.main(), nullptr);
	REQUIRE(tracks.app.waitUntil([&] { return tracks.order() == std::vector<uint64_t>{tempo, signature}; }));

	// Move Selected Tracks to New Folder moves the other tracks and leaves them at the top level.
	tracks.app.call("history.undo");
	tracks.rows(3);
	tracks.click(row(tempo) + " .track-name");
	tracks.click(row(signature) + " .track-name", {"ctrl"});
	tracks.click(row(audio) + " .track-name", {"ctrl"});
	tracks.app.keys().run("track.moveSelectedToNewFolder", Json::object(), tracks.app.main(), nullptr);
	tracks.rows(4);
	const std::vector<uint64_t> order = tracks.order();
	REQUIRE(order.size() == 4);
	CHECK(order[0] == tempo);
	CHECK(order[1] == signature);
	CHECK(tracks.track(tempo).at("parent") == 0);
	CHECK(tracks.track(signature).at("parent") == 0);
	CHECK(tracks.track(order[2]).at("type") == "folder");
	CHECK(tracks.track(audio).at("parent") == order[2]);

	// Duplicate Tracks duplicates the other tracks only.
	tracks.click(row(tempo) + " .track-name");
	tracks.click(row(signature) + " .track-name", {"ctrl"});
	tracks.click(row(audio) + " .track-name", {"ctrl"});
	tracks.app.keys().run("track.duplicateSelected", Json::object(), tracks.app.main(), nullptr);
	tracks.rows(5);
	const std::vector<uint64_t> after = tracks.order();
	for (const char* type : {"tempo", "signature"})
		CHECK(std::count_if(after.begin(), after.end(),
				  [&tracks, type](uint64_t track) { return tracks.track(track).at("type") == type; }) == 1);
}

TEST_CASE("the track controls settings dialog chooses and orders each track type's controls", "[ui]")
{
	Tracks tracks;
	const uint64_t audio = tracks.add({{"type", "audio"}});
	const uint64_t midi = tracks.add({{"type", "midi"}});
	const uint64_t signature = tracks.add({{"type", "signature"}});
	tracks.rows(3);
	const auto controls = [&tracks](uint64_t track)
	{
		std::vector<std::string> names;
		for (const Json& button : elements(tracks.app, row(track) + " button[control]"))
			names.push_back(button.at("attributes").at("control").get<std::string>());
		return names;
	};
	CHECK(controls(audio) ==
		std::vector<std::string>{
			"mute", "solo", "record", "monitor", "read", "write", "channelConfiguration", "showLanes"});
	// The signature track's controls are fixed (reference manual p. 189): the dialog doesn't list them and OK keeps
	// them.
	const auto signatureControls = [&tracks, signature]
	{
		return elements(tracks.app, row(signature) + " [control=signatureLock]").size() +
			elements(tracks.app, row(signature) + " select[control=signatureOptions]").size();
	};
	REQUIRE(tracks.app.waitUntil([&] { return signatureControls() == 2; }));

	const auto open = [&tracks] { return !elements(tracks.app, "#track-controls-dialog").empty(); };
	tracks.click("#track-controls-settings");
	REQUIRE(tracks.app.waitUntil(open));
	// Audio: hide Monitor, show Switch Time Base and move it up before Channel Configuration; Mute stays.
	tracks.click("#visible-controls > [value=monitor]");
	tracks.click("#controls-remove");
	tracks.click("#visible-controls > [value=mute]");
	tracks.click("#controls-remove");
	tracks.click("#hidden-controls > [value=timeBase]");
	tracks.click("#controls-add");
	tracks.click("#controls-up");
	tracks.click("#controls-up");
	CHECK(elements(tracks.app, "#visible-controls > listitem").size() == 8);
	// MIDI: back to the defaults after hiding Read.
	tracks.click("#controls-types > [value=midi]");
	tracks.click("#visible-controls > [value=read]");
	tracks.click("#controls-remove");
	tracks.click("#controls-reset");
	CHECK(elements(tracks.app, "#visible-controls > listitem").size() == 8);
	tracks.click("#controls-ok");
	REQUIRE(tracks.app.waitUntil([&] { return !open(); }));

	REQUIRE(tracks.app.waitUntil(
		[&]
		{
			return controls(audio) ==
				std::vector<std::string>{
					"mute", "solo", "record", "read", "write", "timeBase", "channelConfiguration", "showLanes"};
		}));
	CHECK(controls(midi) ==
		std::vector<std::string>{
			"mute", "solo", "record", "monitor", "read", "write", "latencyCompensation", "showLanes"});
	CHECK(signatureControls() == 2);
	CHECK(tracks.app.call("settings.get", {{"key", "ui.trackControls"}}).at("value").at("audio") ==
		Json{"mute", "solo", "record", "read", "write", "timeBase", "channelConfiguration", "showLanes"});
	// Switch Time Base switches the track's time base.
	tracks.click(row(audio) + " button.timeBase");
	REQUIRE(tracks.app.waitUntil([&] { return tracks.track(audio).at("timeBase") == "linear"; }));
}

TEST_CASE("group and effect tracks can show Switch Time Base in the track list", "[ui]")
{
	Tracks tracks;
	const uint64_t group = tracks.add({{"type", "group"}});
	const uint64_t effect = tracks.add({{"type", "effect"}});
	tracks.rows(2);

	// The track controls settings dialog offers it for both types (reference manual pp. 179-180).
	const auto open = [&tracks] { return !elements(tracks.app, "#track-controls-dialog").empty(); };
	tracks.click("#track-controls-settings");
	REQUIRE(tracks.app.waitUntil(open));
	for (const char* type : {"group", "effect"})
	{
		INFO(type);
		tracks.click(std::string("#controls-types > [value=") + type + "]");
		tracks.click("#hidden-controls > [value=timeBase]");
		tracks.click("#controls-add");
		CHECK(elements(tracks.app, "#visible-controls > [value=timeBase]").size() == 1);
	}
	tracks.click("#controls-ok");
	REQUIRE(tracks.app.waitUntil([&] { return !open(); }));

	for (const uint64_t track : {group, effect})
	{
		INFO(tracks.track(track).at("type"));
		REQUIRE(
			tracks.app.waitUntil([&] { return elements(tracks.app, row(track) + " button.timeBase").size() == 1; }));
		tracks.click(row(track) + " button.timeBase");
		REQUIRE(tracks.app.waitUntil([&] { return tracks.track(track).at("timeBase") == "linear"; }));
		REQUIRE(tracks.app.waitUntil(
			[&] { return !elements(tracks.app, row(track) + " button.timeBase.checked").empty(); }));
	}
}

TEST_CASE("the track list can show a Lock that protects the track's events", "[ui]")
{
	Tracks tracks;
	const std::vector<std::pair<const char*, uint64_t>> added = {{"audio", tracks.add({{"type", "audio"}})},
		{"instrument", tracks.add({{"type", "instrument"}})}, {"midi", tracks.add({{"type", "midi"}})},
		{"group", tracks.add({{"type", "group"}})}, {"effect", tracks.add({{"type", "effect"}})}};
	tracks.rows(added.size());
	const uint64_t midi = added[2].second;
	const Json part = tracks.app.call("midiPart.add", {{"track", midi}, {"position", 0}, {"length", 4 * g_quarter}})
						  .at("part")
						  .at("id");

	// The track controls settings dialog offers it (reference manual pp. 171-180); it doesn't show by default.
	const auto open = [&tracks] { return !elements(tracks.app, "#track-controls-dialog").empty(); };
	tracks.click("#track-controls-settings");
	REQUIRE(tracks.app.waitUntil(open));
	for (const auto& [type, track] : added)
	{
		INFO(type);
		CHECK(elements(tracks.app, row(track) + " button[control=lock]").empty());
		tracks.click(std::string("#controls-types > [value=") + type + "]");
		tracks.click("#hidden-controls > [value=lock]");
		tracks.click("#controls-add");
		CHECK(elements(tracks.app, "#visible-controls > [value=lock]").size() == 1);
	}
	tracks.click("#controls-ok");
	REQUIRE(tracks.app.waitUntil([&] { return !open(); }));

	for (const auto& [type, track] : added)
	{
		INFO(type);
		const std::string button = row(track) + " button[control=lock]";
		REQUIRE(tracks.app.waitUntil([&] { return elements(tracks.app, button).size() == 1; }));
		tracks.click(button);
		REQUIRE(tracks.app.waitUntil([&, id = track] { return tracks.track(id).at("lock") == true; }));
		REQUIRE(tracks.app.waitUntil([&] { return !elements(tracks.app, button + ".checked").empty(); }));
	}
	// Its events show the lock icon (p. 276).
	const std::string mark = ".part-mark.locked[part=" + part.dump() + "]";
	REQUIRE(tracks.app.waitUntil([&] { return elements(tracks.app, mark).size() == 1; }));
	tracks.click(row(midi) + " button[control=lock]");
	REQUIRE(tracks.app.waitUntil([&] { return tracks.track(midi).at("lock") == false; }));
	REQUIRE(tracks.app.waitUntil([&] { return elements(tracks.app, mark).empty(); }));
}

TEST_CASE("the track controls settings dialog offers MIDI Channel for MIDI tracks only", "[ui]")
{
	Tracks tracks;
	const uint64_t midi = tracks.add({{"type", "midi"}});
	tracks.rows(1);

	// MIDI Channel is among the hidden controls of MIDI tracks (reference manual p. 349), not of audio tracks.
	const auto open = [&tracks] { return !elements(tracks.app, "#track-controls-dialog").empty(); };
	tracks.click("#track-controls-settings");
	REQUIRE(tracks.app.waitUntil(open));
	CHECK(elements(tracks.app, "#hidden-controls > [value=midiChannel]").empty()); // audio, the first type
	tracks.click("#controls-types > [value=midi]");
	tracks.click("#hidden-controls > [value=midiChannel]");
	tracks.click("#controls-add");
	CHECK(elements(tracks.app, "#visible-controls > [value=midiChannel]").size() == 1);
	tracks.click("#controls-ok");
	REQUIRE(tracks.app.waitUntil([&] { return !open(); }));

	CHECK(
		tracks.app.call("settings.get", {{"key", "ui.trackControls"}}).at("value").at("midi").back() == "midiChannel");
	CHECK(tracks.app.waitUntil(
		[&] { return elements(tracks.app, row(midi) + " select[control=midiChannel]").size() == 1; }));
}

TEST_CASE("the track list shows ASIO Latency Compensation on MIDI and instrument tracks", "[ui]")
{
	Tracks tracks;
	const uint64_t midi = tracks.add({{"type", "midi"}});
	const uint64_t instrument = tracks.add({{"type", "instrument"}});
	const uint64_t audio = tracks.add({{"type", "audio"}});
	tracks.rows(3);
	CHECK(tracks.channel(midi).at("latencyCompensation") == true);
	CHECK(tracks.channel(instrument).at("latencyCompensation") == true);
	CHECK(tracks.channel(audio).at("latencyCompensation") == false);

	// The track controls settings dialog offers it for MIDI and instrument tracks only (reference manual p. 193).
	const auto open = [&tracks] { return !elements(tracks.app, "#track-controls-dialog").empty(); };
	tracks.click("#track-controls-settings");
	REQUIRE(tracks.app.waitUntil(open));
	CHECK(elements(tracks.app, "#hidden-controls > [value=latencyCompensation]").empty()); // audio
	for (const char* type : {"midi", "instrument"})
	{
		INFO(type);
		tracks.click(std::string("#controls-types > [value=") + type + "]");
		CHECK(elements(tracks.app, "#hidden-controls > [value=latencyCompensation]").empty());
		CHECK(elements(tracks.app, "#visible-controls > [value=latencyCompensation]").size() == 1);
	}
	tracks.click("#controls-ok");
	REQUIRE(tracks.app.waitUntil([&] { return !open(); }));

	for (const uint64_t track : {midi, instrument})
	{
		INFO(tracks.track(track).at("type"));
		REQUIRE(tracks.app.waitUntil(
			[&] { return elements(tracks.app, row(track) + " button.latencyCompensation").size() == 1; }));
		REQUIRE(tracks.app.waitUntil(
			[&] { return !elements(tracks.app, row(track) + " button.latencyCompensation.checked").empty(); }));
	}
	CHECK(elements(tracks.app, row(audio) + " button.latencyCompensation").empty());

	tracks.click(row(midi) + " button.latencyCompensation");
	REQUIRE(tracks.app.waitUntil([&] { return tracks.channel(midi).at("latencyCompensation") == false; }));
	REQUIRE(tracks.app.waitUntil(
		[&] { return elements(tracks.app, row(midi) + " button.latencyCompensation.checked").empty(); }));
	tracks.click(row(midi) + " button.latencyCompensation");
	REQUIRE(tracks.app.waitUntil([&] { return tracks.channel(midi).at("latencyCompensation") == true; }));
	REQUIRE(tracks.app.waitUntil(
		[&] { return !elements(tracks.app, row(midi) + " button.latencyCompensation.checked").empty(); }));

	// Where it does not apply, such as when a control layout lists it for audio tracks, it is disabled.
	Json controls = tracks.app.call("settings.get", {{"key", "ui.trackControls"}}).at("value");
	controls["audio"].push_back("latencyCompensation");
	tracks.app.call("settings.set", {{"key", "ui.trackControls"}, {"value", controls}});
	REQUIRE(tracks.app.waitUntil(
		[&] { return elements(tracks.app, row(audio) + " button.latencyCompensation").size() == 1; }));
	CHECK(elements(tracks.app, row(audio) + " button.latencyCompensation[disabled]").size() == 1);
}

TEST_CASE("the track controls settings dialog offers Programs for MIDI and instrument tracks", "[ui]")
{
	Tracks tracks;
	const uint64_t midi = tracks.add({{"type", "midi"}});
	const uint64_t instrument = tracks.add({{"type", "instrument"}});
	tracks.rows(2);

	// Programs is among the hidden controls of MIDI and instrument tracks (reference manual pp. 194-195), not of audio
	// tracks.
	const auto open = [&tracks] { return !elements(tracks.app, "#track-controls-dialog").empty(); };
	tracks.click("#track-controls-settings");
	REQUIRE(tracks.app.waitUntil(open));
	CHECK(elements(tracks.app, "#hidden-controls > [value=program]").empty()); // audio, the first type
	for (const char* type : {"midi", "instrument"})
	{
		tracks.click(std::string("#controls-types > [value=") + type + "]");
		tracks.click("#hidden-controls > [value=program]");
		tracks.click("#controls-add");
		CHECK(elements(tracks.app, "#visible-controls > [value=program]").size() == 1);
	}
	tracks.click("#controls-ok");
	REQUIRE(tracks.app.waitUntil([&] { return !open(); }));

	const Json controls = tracks.app.call("settings.get", {{"key", "ui.trackControls"}}).at("value");
	CHECK(controls.at("midi").back() == "program");
	CHECK(controls.at("instrument").back() == "program");
	for (const uint64_t track : {midi, instrument})
		CHECK(tracks.app.waitUntil(
			[&] { return elements(tracks.app, row(track) + " select[control=program]").size() == 1; }));
}

TEST_CASE("the track controls settings dialog offers Volume and Pan for audio and MIDI tracks", "[ui]")
{
	Tracks tracks;
	const uint64_t audio = tracks.add({{"type", "audio"}});
	const uint64_t midi = tracks.add({{"type", "midi"}});
	const uint64_t marker = tracks.add({{"type", "marker"}});
	tracks.rows(3);

	// Reference manual pp. 192-193: Volume and Pan are track controls of audio and MIDI tracks.
	const auto open = [&tracks] { return !elements(tracks.app, "#track-controls-dialog").empty(); };
	tracks.click("#track-controls-settings");
	REQUIRE(tracks.app.waitUntil(open));
	for (const char* control : {"volume", "pan"})
	{
		INFO(control);
		tracks.click(std::string("#hidden-controls > [value=") + control + "]");
		tracks.click("#controls-add");
		CHECK(elements(tracks.app, std::string("#visible-controls > [value=") + control + "]").size() == 1);
	}
	tracks.click("#controls-types > [value=midi]");
	for (const char* control : {"volume", "pan"})
	{
		INFO(control);
		tracks.click(std::string("#hidden-controls > [value=") + control + "]");
		tracks.click("#controls-add");
		CHECK(elements(tracks.app, std::string("#visible-controls > [value=") + control + "]").size() == 1);
	}
	tracks.click("#controls-types > [value=marker]");
	for (const char* control : {"volume", "pan"})
		CHECK(elements(tracks.app, std::string("#hidden-controls > [value=") + control + "]").empty());
	tracks.click("#controls-ok");
	REQUIRE(tracks.app.waitUntil([&] { return !open(); }));

	const Json controls = tracks.app.call("settings.get", {{"key", "ui.trackControls"}}).at("value");
	CHECK(controls.at("audio").back() == "pan");
	CHECK(controls.at("midi").back() == "pan");
	for (const uint64_t track : {audio, midi})
	{
		CHECK(tracks.app.waitUntil(
			[&]
			{
				return elements(tracks.app, row(track) + " slider[control=volume]").size() == 1 &&
					elements(tracks.app, row(track) + " slider[control=pan]").size() == 1;
			}));
	}
	CHECK(elements(tracks.app, row(marker) + " slider[control=volume]").empty());
	CHECK(elements(tracks.app, row(marker) + " slider[control=pan]").empty());

	// The audio channel's sliders show its volume and pan, and the MIDI channel's its MIDI volume and pan.
	tracks.app.call("channel.set", {{"channel", tracks.channel(audio).at("id")}, {"volume", -6.5}, {"pan", -0.25}});
	tracks.app.call("channel.set", {{"channel", tracks.channel(midi).at("id")}, {"midiVolume", 90}, {"midiPan", 20}});
	const auto sliderValue = [&tracks](uint64_t track, const char* control) -> std::optional<double>
	{
		const Json found = elements(tracks.app, row(track) + " slider[control=" + control + "]");
		if (found.size() != 1)
			return std::nullopt;
		const std::string text = found[0].at("attributes").value("value", "");
		if (text.empty())
			return std::nullopt;
		try
		{
			return std::stod(text);
		}
		catch (const std::exception&)
		{
			return std::nullopt;
		}
	};
	REQUIRE(tracks.app.waitUntil(
		[&]
		{
			const std::optional<double> volume = sliderValue(audio, "volume");
			const std::optional<double> pan = sliderValue(audio, "pan");
			const std::optional<double> midiVolume = sliderValue(midi, "volume");
			const std::optional<double> midiPan = sliderValue(midi, "pan");
			return volume.has_value() && pan.has_value() && midiVolume.has_value() && midiPan.has_value() &&
				std::abs(*volume + 6.5) < 0.001 && std::abs(*pan + 0.25) < 0.001 && *midiVolume == 90.0 &&
				*midiPan == 20.0;
		}));
}

TEST_CASE("the track list's Volume and Pan sliders edit the channels in one undo step per drag", "[ui]")
{
	Tracks tracks;
	const uint64_t audio = tracks.add({{"type", "audio"}});
	const uint64_t midi = tracks.add({{"type", "midi"}});
	tracks.app.call("settings.set",
		{{"key", "ui.trackControls"},
			{"value",
				{{"audio", Json::array({"mute", "solo", "volume", "pan"})},
					{"midi", Json::array({"mute", "solo", "volume", "pan"})}}}});
	tracks.app.call("channel.set", {{"channel", tracks.channel(audio).at("id")}, {"volume", -6.0}, {"pan", 0.0}});
	tracks.app.call("channel.set", {{"channel", tracks.channel(midi).at("id")}, {"midiVolume", 90}, {"midiPan", 64}});
	REQUIRE(tracks.app.waitUntil(
		[&]
		{
			return elements(tracks.app, row(audio) + " slider[control=volume]").size() == 1 &&
				elements(tracks.app, row(midi) + " slider[control=volume]").size() == 1;
		}));
	tracks.app.shell().step(std::chrono::milliseconds(0));

	const auto sliderValue = [&tracks](uint64_t track, const char* control) -> double
	{
		const Json found = elements(tracks.app, row(track) + " slider[control=" + control + "]");
		REQUIRE(found.size() == 1);
		return std::stod(found[0].at("attributes").value("value", "nan"));
	};
	const auto drag = [&tracks](uint64_t track, const char* control, int dx)
	{
		const Json box = tracks.box(row(track) + " slider[control=" + control + "]");
		const int y = static_cast<int>(box.at("y").get<double>() + (box.at("height").get<double>() / 2.0));
		const int x = static_cast<int>(box.at("x").get<double>() + (box.at("width").get<double>() / 2.0));
		tracks.app.ui().drag(std::nullopt, {"", 0, ui::Point{x, y}}, {"", 0, ui::Point{std::max(1, x + dx), y}});
	};
	const auto position = [&tracks] { return tracks.app.call("history.get").at("position").get<int64_t>(); };
	const auto lastAction = [&tracks]
	{
		const Json history = tracks.app.call("history.get");
		return history.at("steps").at(history.at("position").get<size_t>() - 1).at("action");
	};

	// Volume: a drag to the left end is silence and one undo step.
	int64_t before = position();
	drag(audio, "volume", -400);
	REQUIRE(tracks.app.waitUntil([&] { return tracks.channel(audio).at("volume") == -144.0; }));
	REQUIRE(tracks.app.waitUntil([&] { return position() == before + 1; }));
	CHECK(lastAction() == "Change Volume");
	tracks.app.call("history.undo");
	REQUIRE(
		tracks.app.waitUntil([&] { return std::abs(tracks.channel(audio).at("volume").get<double>() + 6.0) < 0.001; }));
	REQUIRE(tracks.app.waitUntil([&] { return std::abs(sliderValue(audio, "volume") + 6.0) < 0.001; }));
	// The slider has the mixer faders' scale: -6 dB is at 0.55.
	const std::string slider = row(audio) + " slider[control=volume]";
	CHECK(std::abs((tracks.box(slider + " .slider-fill").at("width").get<double>() /
					   tracks.box(slider + " .slider-track").at("width").get<double>()) -
			  0.55) < 0.03);

	// Pan: a drag to the right end is 1, one undo step.
	before = position();
	drag(audio, "pan", 400);
	REQUIRE(
		tracks.app.waitUntil([&] { return std::abs(tracks.channel(audio).at("pan").get<double>() - 1.0) < 0.001; }));
	REQUIRE(tracks.app.waitUntil([&] { return position() == before + 1; }));
	CHECK(lastAction() == "Change Pan");

	// MIDI channel: Volume is midiVolume 0 to 127, a drag to the right end is 127.
	before = position();
	drag(midi, "volume", 400);
	REQUIRE(tracks.app.waitUntil([&] { return tracks.channel(midi).at("midiVolume") == 127; }));
	REQUIRE(tracks.app.waitUntil([&] { return position() == before + 1; }));
	CHECK(lastAction() == "Change Volume");

	// Another client's change shows in the sliders.
	tracks.app.call("channel.set", {{"channel", tracks.channel(midi).at("id")}, {"midiPan", 33}});
	REQUIRE(tracks.app.waitUntil([&] { return std::abs(sliderValue(midi, "pan") - 33.0) < 0.001; }));
}

TEST_CASE("the track controls settings dialog keeps the tempo track's controls and chooses them", "[ui]")
{
	Tracks tracks;
	const uint64_t tempo = tracks.add({{"type", "tempo"}});
	tracks.rows(1);
	const auto controls = [&tracks](uint64_t track)
	{
		std::vector<std::string> names;
		for (const Json& control : elements(tracks.app, row(track) + " [control]"))
			names.push_back(control.at("attributes").at("control").get<std::string>());
		return names;
	};
	const auto setting = [&tracks]
	{ return tracks.app.call("settings.get", {{"key", "ui.trackControls"}}).at("value").value("tempo", Json()); };
	const std::vector<std::string> all{"tempoTrack", "tempoLock", "currentTempo", "tempoType"};
	REQUIRE(tracks.app.waitUntil([&] { return controls(tempo) == all; }));
	// By default the four fit on one line of the tempo track's controls area (reference manual p. 162).
	const Json button = tracks.box(row(tempo) + " [control=tempoTrack]");
	const Json type = tracks.box(row(tempo) + " select.tempo-type");
	CHECK(type.at("y").get<int>() < button.at("y").get<int>() + button.at("height").get<int>());

	const auto open = [&tracks] { return !elements(tracks.app, "#track-controls-dialog").empty(); };
	// OK without touching the tempo track keeps its controls.
	tracks.click("#track-controls-settings");
	REQUIRE(tracks.app.waitUntil(open));
	tracks.click("#controls-ok");
	REQUIRE(tracks.app.waitUntil([&] { return !open(); }));
	CHECK(setting() == Json(all));
	tracks.app.shell().step(std::chrono::milliseconds(0));
	CHECK(controls(tempo) == all);

	// Its type lists its own controls, without Mute or Solo; hiding Type of New Tempo Points takes it off the row.
	tracks.click("#track-controls-settings");
	REQUIRE(tracks.app.waitUntil(open));
	tracks.click("#controls-types > [value=tempo]");
	std::vector<std::string> visible;
	for (const Json& item : elements(tracks.app, "#visible-controls > listitem"))
		visible.push_back(item.at("attributes").at("value").get<std::string>());
	CHECK(visible == all);
	tracks.click("#visible-controls > [value=tempoType]");
	tracks.click("#controls-remove");
	tracks.click("#controls-ok");
	REQUIRE(tracks.app.waitUntil([&] { return !open(); }));
	CHECK(setting() == Json{"tempoTrack", "tempoLock", "currentTempo"});
	REQUIRE(tracks.app.waitUntil([&] { return elements(tracks.app, row(tempo) + " select.tempo-type").empty(); }));
	CHECK(controls(tempo) == std::vector<std::string>{"tempoTrack", "tempoLock", "currentTempo"});
}

TEST_CASE("the divider beside the track list sizes it, and the width comes back after a restart", "[ui]")
{
	test::UiApp app({1000, 500});
	app.setDpRatio(1.0F);
	app.appUi().showProject();
	const uint64_t audio = app.call("track.add", {{"type", "audio"}}).at("track").at("id").get<uint64_t>();
	REQUIRE(app.waitUntil([&] { return elements(app, row(audio)).size() == 1; }));
	app.shell().step(std::chrono::milliseconds(0));
	const auto box = [&app](const std::string& selector)
	{
		const Json found = elements(app, selector);
		REQUIRE(found.size() == 1);
		return found[0].at("box");
	};
	const auto x = [&box](const std::string& selector) { return box(selector).at("x").get<int>(); };
	const auto width = [&box](const std::string& selector) { return box(selector).at("width").get<int>(); };
	const int lanes = x("event-lanes.events") - x("#event-display");
	// The track list, its rows, the divider and the event display with its lanes, which takes the rest of the main
	// zone.
	const auto follows = [&](int expected)
	{
		CHECK(width("#track-list") == expected);
		CHECK(width(row(audio)) == expected);
		CHECK(x("splitter[for=trackList]") == x("#track-list") + expected);
		CHECK(x("#event-display") == x("splitter[for=trackList]") + width("splitter[for=trackList]"));
		CHECK(x("#event-display") + width("#event-display") == x("#main-zone") + width("#main-zone"));
		CHECK(x("event-lanes.events") - x("#event-display") == lanes);
	};
	const auto project = [&app]
	{
		const Json layout = app.call("settings.get", {{"key", "ui.layout"}}).at("value");
		return layout.value("windows", Json::object()).value("project", Json::object());
	};
	const auto saved = [&project] { return project().value("sizes", Json::object()).value("trackList", 0.0); };
	const auto layout = [&app](const Json& sizes)
	{ app.call("settings.set", {{"key", "ui.layout"}, {"value", {{"windows", {{"project", {{"sizes", sizes}}}}}}}}); };
	const auto drag = [&](int dx)
	{
		const Json splitter = box("splitter[for=trackList]");
		const ui::Point from{splitter.at("x").get<int>() + (splitter.at("width").get<int>() / 2),
			splitter.at("y").get<int>() + (splitter.at("height").get<int>() / 2)};
		app.ui().drag(std::nullopt, {"", 0, from}, {"", 0, ui::Point{from.x + dx, from.y}});
		app.shell().step(std::chrono::milliseconds(0));
	};
	follows(280);

	// Dragging the divider sizes the track list; the event display follows, and ui.layout keeps the width.
	drag(60);
	follows(340);
	REQUIRE(app.waitUntil([&] { return saved() == 340.0; }));
	drag(-25);
	follows(315);
	REQUIRE(app.waitUntil([&] { return saved() == 315.0; }));

	// Not below the track list's minimum, nor so far that the event display goes below its own.
	const int most = width("#main-zone") - width("splitter[for=trackList]") - 72;
	drag(-1000);
	follows(120);
	drag(2000);
	follows(most);

	// A double click doesn't hide the track list, as it hides a zone.
	const Json splitter = box("splitter[for=trackList]");
	app.ui().click(std::nullopt,
		{"", 0,
			ui::Point{splitter.at("x").get<int>() + (splitter.at("width").get<int>() / 2),
				splitter.at("y").get<int>() + (splitter.at("height").get<int>() / 2)}},
		ui::MouseButton::Left, 2, {});
	app.shell().step(std::chrono::milliseconds(0));
	app.shell().step(std::chrono::milliseconds(0));
	CHECK(elements(app, "#track-list").at(0).at("visible").get<bool>());
	follows(most);
	CHECK(!project().value("strips", Json::object()).contains("trackList"));

	// ui.layout from another client sizes it too, as Docking::setSize does; a size too large for the window is held
	// where the event display keeps its minimum.
	layout({{"trackList", 300}});
	REQUIRE(app.waitUntil([&] { return width("#track-list") == 300; }));
	app.shell().step(std::chrono::milliseconds(0));
	follows(300);
	app.appUi().docking().setSize("project", "trackList", 333);
	app.shell().step(std::chrono::milliseconds(0));
	follows(333);
	CHECK(app.appUi().docking().layout().at("windows").at("project").at("sizes").at("trackList") == 333.0);
	layout({{"trackList", 1e300}});
	REQUIRE(app.waitUntil([&] { return width("#track-list") == most; }));
	app.shell().step(std::chrono::milliseconds(0));
	follows(most);

	// A window too narrow for both takes the room from the track list once the event display is at its minimum.
	layout({{"trackList", 600}});
	REQUIRE(app.waitUntil([&] { return width("#track-list") == 600; }));
	const ui::Rect bounds = app.shell().bounds(app.main().id());
	app.shell().setBounds(app.main().id(), {bounds.x, bounds.y, 500, bounds.height});
	REQUIRE(app.waitUntil([&] { return width("#main-zone") == 500 - (2 * 4); })); // 4 dp to either side
	app.shell().step(std::chrono::milliseconds(0));
	follows(500 - (2 * 4) - width("splitter[for=trackList]") - 72);
	app.shell().setBounds(app.main().id(), bounds);
	REQUIRE(app.waitUntil([&] { return width("#main-zone") == 1000 - (2 * 4); }));
	app.shell().step(std::chrono::milliseconds(0));
	follows(600);

	// Squeezed by a side zone, the main zone keeps the column's 200 dp, which the track list at its minimum, the
	// divider and the event display at its minimum fill.
	app.appUi().docking().setVisible("project", "left", true);
	app.appUi().docking().setSize("project", "left", 900);
	app.shell().step(std::chrono::milliseconds(0));
	CHECK(width("#main-zone") == 200);
	follows(120);

	// It is in dp, so a larger UI scale makes it wider in pixels.
	app.appUi().docking().setVisible("project", "left", false);
	layout({{"trackList", 300}});
	REQUIRE(app.waitUntil([&] { return width("#track-list") == 300; }));
	app.setDpRatio(2.0F);
	app.shell().step(std::chrono::milliseconds(0));
	CHECK(width("#track-list") == 600);
	app.setDpRatio(1.0F);
	app.shell().step(std::chrono::milliseconds(0));

	// The width dragged last comes back after a restart, with a new project.
	drag(20);
	follows(320);
	REQUIRE(app.waitUntil([&] { return saved() == 320.0; }));
	app.restart();
	app.setDpRatio(1.0F);
	app.appUi().showProject();
	const uint64_t again = app.call("track.add", {{"type", "audio"}}).at("track").at("id").get<uint64_t>();
	REQUIRE(app.waitUntil([&] { return elements(app, row(again)).size() == 1; }));
	app.shell().step(std::chrono::milliseconds(0));
	CHECK(width("#track-list") == 320);
	CHECK(width(row(again)) == 320);
	CHECK(x("#event-display") == x("splitter[for=trackList]") + width("splitter[for=trackList]"));
}

TEST_CASE("the track name width and each track type's controls area width come from the settings dialog", "[ui]")
{
	Tracks tracks;
	const uint64_t audio = tracks.add({{"type", "audio"}});
	const uint64_t midi = tracks.add({{"type", "midi"}});
	// An audio track two folders deep.
	const uint64_t outer = tracks.add({{"type", "folder"}});
	const uint64_t inner = tracks.add({{"type", "folder"}, {"parent", outer}});
	const uint64_t deep = tracks.add({{"type", "audio"}, {"parent", inner}});
	tracks.rows(5);
	const auto width = [&tracks](const std::string& selector) { return tracks.box(selector).at("width").get<int>(); };
	const auto right = [&tracks](const std::string& selector)
	{
		const Json box = tracks.box(selector);
		return box.at("x").get<int>() + box.at("width").get<int>();
	};
	// The lines a row's controls take, by their buttons' tops.
	const auto lines = [&tracks](uint64_t track)
	{
		std::set<int> tops;
		for (const Json& button : elements(tracks.app, row(track) + " button[control]"))
			tops.insert(button.at("box").at("y").get<int>());
		return tops.size();
	};
	const auto trackList = [&tracks](int dp)
	{
		tracks.app.call("settings.set",
			{{"key", "ui.layout"}, {"value", {{"windows", {{"project", {{"sizes", {{"trackList", dp}}}}}}}}}});
		REQUIRE(tracks.app.waitUntil([&] { return tracks.box("#track-list").at("width") == dp; }));
		tracks.app.shell().step(std::chrono::milliseconds(0));
	};
	// By default names and controls areas are 120 dp wide, with audio's controls on two lines. Two folders deep, the
	// name gives way, so that the controls still show whole.
	CHECK(width(row(audio) + " .track-name") == 120);
	CHECK(width(row(midi) + " .track-name") == 120);
	CHECK(width(row(audio) + " .track-controls") == 120);
	CHECK(lines(audio) == 2);
	CHECK(width(row(deep) + " .track-name") < 120);
	CHECK(width(row(deep) + " .track-controls") == 120);
	CHECK(right(row(deep) + " .track-controls") <= right(row(deep)));
	CHECK(lines(deep) == 2);

	// The dialog keeps what it doesn't know of the setting, e.g. from a later GNUbase.
	tracks.app.call("settings.set",
		{{"key", "ui.trackWidths"},
			{"value", {{"name", 120}, {"controls", {{"audio", 120}, {"chord", 200}}}, {"channel", 60}}}});

	const auto open = [&tracks] { return !elements(tracks.app, "#track-controls-dialog").empty(); };
	const auto type = [&tracks](const std::string& selector, const std::string& text)
	{
		tracks.click(selector, {}, 2);
		tracks.app.ui().key(std::nullopt, "Mod+A");
		tracks.app.ui().text(std::nullopt, text);
		tracks.app.ui().key(std::nullopt, "Enter");
		tracks.app.shell().step(std::chrono::milliseconds(0));
	};
	const auto value = [&tracks](const std::string& selector)
	{ return elements(tracks.app, selector).at(0).at("attributes").value("value", ""); };
	tracks.click("#track-controls-settings");
	REQUIRE(tracks.app.waitUntil(open));
	CHECK(value("#track-name-width") == "120");
	CHECK(value("#controls-area-width") == "120");
	// Track Name Width is global; Controls Area Width is the selected type's, here audio's.
	type("#track-name-width", "130");
	type("#controls-area-width", "48");
	// MIDI's own width, which Reset sets back to its default.
	tracks.click("#controls-types > [value=midi]");
	CHECK(value("#controls-area-width") == "120");
	type("#controls-area-width", "60");
	tracks.click("#controls-reset");
	CHECK(value("#controls-area-width") == "120");
	tracks.click("#controls-types > [value=audio]");
	CHECK(value("#controls-area-width") == "48");
	// Ctrl-click sets the type's default from the engine's setting defaults.
	tracks.click("#controls-types > [value=tempo]");
	CHECK(value("#controls-area-width") == "168");
	type("#controls-area-width", "100");
	CHECK(value("#controls-area-width") == "100");
	tracks.click("#controls-area-width", {"ctrl"});
	CHECK(value("#controls-area-width") == "168");
	tracks.click("#controls-types > [value=audio]");
	// Out of range, it is held at the field's limits; Ctrl-click sets the default.
	type("#track-name-width", "5000");
	CHECK(value("#track-name-width") == "400");
	tracks.click("#track-name-width", {"ctrl"});
	CHECK(value("#track-name-width") == "120");
	type("#track-name-width", "130");
	tracks.click("#controls-ok");
	REQUIRE(tracks.app.waitUntil([&] { return !open(); }));

	const Json saved = tracks.app.call("settings.get", {{"key", "ui.trackWidths"}}).at("value");
	CHECK(saved.at("name") == 130);
	CHECK(saved.at("controls").at("audio") == 48);
	CHECK(saved.at("controls").at("midi") == 120);
	CHECK(saved.at("controls").at("chord") == 200);
	CHECK(saved.at("channel") == 60);
	REQUIRE(tracks.app.waitUntil([&] { return width(row(audio) + " .track-name") == 130; }));
	CHECK(width(row(midi) + " .track-name") == 130);

	// Each controls area is as wide as its type's width, whatever the track list's: audio's controls wrap onto four
	// lines of two, MIDI's onto two. In a narrow track list the names give way.
	CHECK(width(row(audio) + " .track-controls") == 48);
	CHECK(lines(audio) == 4);
	CHECK(lines(midi) == 2);
	trackList(500);
	CHECK(width(row(audio) + " .track-controls") == 48);
	CHECK(lines(audio) == 4);
	trackList(200);
	CHECK(width(row(audio) + " .track-controls") == 48);
	CHECK(width(row(midi) + " .track-controls") == 120);
	CHECK(width(row(midi) + " .track-name") < 130);
	CHECK(right(row(midi) + " .track-controls") <= right(row(midi)));

	// From another client: a type left out has the default controls area width.
	tracks.app.call("settings.set", {{"key", "ui.trackWidths"}, {"value", {{"name", 90}}}});
	trackList(300);
	REQUIRE(tracks.app.waitUntil([&] { return width(row(audio) + " .track-name") == 90; }));
	CHECK(width(row(audio) + " .track-controls") == 120);
	CHECK(lines(audio) == 2);
}

TEST_CASE("missing track widths use each type's default and keep tempo controls on one line", "[ui]")
{
	Tracks tracks;
	tracks.app.call("settings.set", {{"key", "ui.trackWidths"}, {"value", {{"name", 90}}}});
	const uint64_t tempo = tracks.add({{"type", "tempo"}});
	const uint64_t marker = tracks.add({{"type", "marker"}});
	const uint64_t chord = tracks.add({{"type", "chord"}});
	const uint64_t transpose = tracks.add({{"type", "transpose"}});
	tracks.rows(4);
	CHECK(tracks.box(row(tempo) + " .track-controls").at("width") == 168);
	CHECK(tracks.box(row(marker) + " .track-controls").at("width") == 140);
	CHECK(tracks.box(row(chord) + " .track-controls").at("width") == 160);
	CHECK(tracks.box(row(transpose) + " .track-controls").at("width") == 120);
	const Json controls = elements(tracks.app, row(tempo) + " .track-controls > [control]");
	REQUIRE(controls.size() == 4);
	std::set<int> tops;
	for (const Json& control : controls)
		tops.insert(control.at("box").at("y").get<int>());
	CHECK(tops.size() == 1);
	tracks.click("#track-controls-settings");
	REQUIRE(tracks.app.waitUntil([&] { return !elements(tracks.app, "#track-controls-dialog").empty(); }));
	tracks.click("#controls-types > [value=tempo]");
	CHECK(elements(tracks.app, "#controls-area-width").at(0).at("attributes").at("value") == "168");
	CHECK(elements(tracks.app, "#controls-area-width").at(0).at("attributes").value("default", "") == "168");
	// Ctrl-click sets the engine's default, not a copy in the dialog.
	tracks.click("#controls-area-width", {}, 2);
	tracks.app.ui().key(std::nullopt, "Mod+A");
	tracks.app.ui().text(std::nullopt, "80");
	tracks.app.ui().key(std::nullopt, "Enter");
	tracks.app.shell().step(std::chrono::milliseconds(0));
	CHECK(elements(tracks.app, "#controls-area-width").at(0).at("attributes").at("value") == "80");
	tracks.click("#controls-area-width", {"ctrl"});
	CHECK(elements(tracks.app, "#controls-area-width").at(0).at("attributes").at("value") == "168");
	tracks.click("#controls-reset");
	CHECK(elements(tracks.app, "#controls-area-width").at(0).at("attributes").at("value") == "168");
	tracks.click("#controls-ok");
	REQUIRE(tracks.app.waitUntil([&] { return elements(tracks.app, "#track-controls-dialog").empty(); }));
	CHECK(tracks.box(row(tempo) + " .track-controls").at("width") == 168);
	// An explicit width still wins over the default, including zero.
	tracks.app.call(
		"settings.set", {{"key", "ui.trackWidths"}, {"value", {{"name", 90}, {"controls", {{"tempo", 0}}}}}});
	REQUIRE(tracks.app.waitUntil([&] { return tracks.box(row(tempo) + " .track-controls").at("width") == 0; }));
}

TEST_CASE("an empty controls area takes no room in a narrow track list", "[ui]")
{
	Tracks tracks;
	tracks.app.call("settings.set", {{"key", "ui.trackControls"}, {"value", {{"marker", Json::array()}}}});
	const uint64_t marker = tracks.add({{"type", "marker"}, {"name", "Markers"}});
	tracks.rows(1);
	tracks.app.call("settings.set",
		{{"key", "ui.layout"}, {"value", {{"windows", {{"project", {{"sizes", {{"trackList", 120}}}}}}}}}});
	REQUIRE(tracks.app.waitUntil([&] { return tracks.box("#track-list").at("width") == 120; }));
	tracks.app.shell().step(std::chrono::milliseconds(0));
	CHECK(tracks.box(row(marker) + " .track-controls").at("width") == 0);
	const Json name = tracks.box(row(marker) + " .track-name");
	CHECK(name.at("width").get<int>() > 0);
	CHECK(name.at("x").get<int>() + name.at("width").get<int>() <=
		tracks.box(row(marker)).at("x").get<int>() + tracks.box(row(marker)).at("width").get<int>());
}

TEST_CASE("a size set before a window is attached isn't stored as a zone's", "[ui]")
{
	test::UiApp app({1000, 500});
	app.setDpRatio(1.0F);
	ui::Docking& docking = app.appUi().docking();
	docking.setSize("project", "trackList", 333);
	const auto project = [&docking]
	{
		const Json layout = docking.layout();
		return layout.value("windows", Json::object()).value("project", Json::object());
	};
	CHECK(!project().value("zones", Json::object()).contains("trackList"));
	CHECK(!project().value("sizes", Json::object()).contains("trackList"));
	app.appUi().showProject();
	const uint64_t audio = app.call("track.add", {{"type", "audio"}}).at("track").at("id").get<uint64_t>();
	REQUIRE(app.waitUntil([&] { return elements(app, row(audio)).size() == 1; }));
	app.shell().step(std::chrono::milliseconds(0));
	CHECK(elements(app, "#track-list").at(0).at("box").at("width") == 280);
	// Attached, the window knows the name, and a size set now applies.
	docking.setSize("project", "trackList", 333);
	REQUIRE(app.waitUntil([&] { return elements(app, "#track-list").at(0).at("box").at("width") == 333; }));
	app.shell().step(std::chrono::milliseconds(0));
	CHECK(docking.layout().at("windows").at("project").at("sizes").at("trackList") == 333.0);
}

TEST_CASE("the context menu cleans up the selected tracks' lanes and makes tracks of them", "[ui]")
{
	Tracks tracks;
	const uint64_t midi = tracks.add({{"type", "midi"}, {"name", "Bass"}});
	const auto part = [&tracks, midi](int lane, bool mute)
	{
		const Json id =
			tracks.app.call("midiPart.add", {{"track", midi}, {"position", 0}, {"length", 1920 * 896}, {"lane", lane}})
				.at("part")
				.at("id");
		tracks.app.call("event.set", {{"events", {id}}, {"mute", mute}});
		return id.get<uint64_t>();
	};
	part(0, true);
	const uint64_t played = part(1, false);
	const uint64_t too = part(3, false);
	tracks.rows(1);
	tracks.rightClick(midi);
	tracks.menuOpen();
	tracks.choose("track.cleanUpLanesSelected");
	REQUIRE(tracks.app.waitUntil([&] { return tracks.app.call("project.get").at("midiParts").size() == 2; }));
	CHECK(tracks.find("midiParts", played).at("lane") == 0);
	CHECK(tracks.find("midiParts", too).at("lane") == 1);

	tracks.rightClick(midi);
	tracks.menuOpen();
	tracks.choose("track.createFromLanesSelected");
	tracks.rows(3);
	const std::vector<uint64_t> order = tracks.order();
	CHECK(order.front() == midi);
	CHECK(tracks.track(order.at(1)).at("name") == "Bass Lane 1");
	CHECK(tracks.find("midiParts", played).at("track") == order.at(1));
	CHECK(tracks.find("midiParts", too).at("track") == order.at(2));
	tracks.app.call("history.undo");
	tracks.rows(1);
}

TEST_CASE("Show Lanes in a track's row shows its lanes with their headers, whose Solo plays only them (#3371)", "[ui]")
{
	Tracks tracks;
	const uint64_t midi = tracks.add({{"type", "midi"}});
	const uint64_t group = tracks.add({{"type", "group"}});
	for (const int lane : {0, 1})
		tracks.app.call("midiPart.add", {{"track", midi}, {"position", 0}, {"length", 1920 * 8}, {"lane", lane}});
	tracks.rows(2);
	const std::string button = row(midi) + " button[control=showLanes]";
	const std::string headers = row(midi) + " .lane-row";
	const auto on = [&tracks](const std::string& selector)
	{ return hasClass(elements(tracks.app, selector).at(0), "checked"); };
	CHECK(elements(tracks.app, row(group) + " button[control=showLanes]").empty());
	REQUIRE(elements(tracks.app, button).size() == 1);
	CHECK(!on(button));
	CHECK(elements(tracks.app, headers).empty());

	tracks.click(button);
	REQUIRE(tracks.app.waitUntil([&] { return tracks.display.laneTakes() == std::vector<int>{-1, 0, 1, -1}; }));
	REQUIRE(tracks.app.waitUntil([&] { return elements(tracks.app, headers).size() == 2; }));
	CHECK(on(button));
	CHECK(elements(tracks.app, headers + " .lane-name").at(1).value("text", "") == "Lane 2");
	// Level with the lanes in the event display, above the next track's row.
	const int top = elements(tracks.app, "event-lanes.events").at(0).at("box").at("y").get<int>();
	const auto height = static_cast<int>(ui::g_trackHeight);
	for (const int lane : {0, 1})
	{
		const Json box = elements(tracks.app, headers).at(static_cast<size_t>(lane)).at("box");
		CHECK(box.at("y") == top + ((lane + 1) * height));
		CHECK(box.at("height") == height);
	}
	CHECK(tracks.box(row(group)).at("y") == top + (3 * height));

	// Solo on lane 2, then on lane 1 too, then off again; the track's own lane shows what the solo silences as muted.
	const auto solo = [&midi](int lane)
	{ return row(midi) + " .lane-row[take=\"" + std::to_string(lane) + "\"] .lane-solo"; };
	const auto lanes = [&] { return tracks.track(midi).at("soloLanes"); };
	const auto muted = [&tracks]
	{
		Rml::Element* found = tracks.app.main().context().GetDocument(0)->QuerySelector("event-lanes.muted-events");
		return dynamic_cast<ui::EventLanes&>(*found).lanes().at(0).events.size();
	};
	tracks.click(solo(1));
	CHECK(on(solo(1))); // at once
	REQUIRE(tracks.app.waitUntil([&] { return lanes() == Json{1}; }));
	REQUIRE(tracks.app.waitUntil([&] { return muted() == 1; }));
	tracks.click(solo(0));
	REQUIRE(tracks.app.waitUntil([&] { return lanes() == Json{0, 1}; }));
	REQUIRE(tracks.app.waitUntil([&] { return muted() == 0; }));
	tracks.click(solo(1));
	REQUIRE(tracks.app.waitUntil([&] { return lanes() == Json{0}; }));
	CHECK(!on(solo(1)));
	tracks.app.call("history.undo");
	REQUIRE(tracks.app.waitUntil([&] { return on(solo(1)); }));

	tracks.click(button);
	REQUIRE(tracks.app.waitUntil([&] { return elements(tracks.app, headers).empty(); }));
	CHECK(!on(button));
}

TEST_CASE("lanes are selected, reordered and sized by their headers (#3371)", "[ui]")
{
	Tracks tracks;
	const uint64_t midi = tracks.add({{"type", "midi"}});
	const uint64_t group = tracks.add({{"type", "group"}});
	std::vector<uint64_t> parts;
	for (const int lane : {0, 1, 2})
		parts.push_back(
			tracks.app.call("midiPart.add", {{"track", midi}, {"position", 0}, {"length", 1920 * 8}, {"lane", lane}})
				.at("part")
				.at("id")
				.get<uint64_t>());
	tracks.rows(2);
	tracks.click(row(midi) + " button[control=showLanes]");
	const auto header = [&midi](int lane) { return row(midi) + " .lane-row[take=\"" + std::to_string(lane) + "\"]"; };
	REQUIRE(tracks.app.waitUntil([&] { return elements(tracks.app, row(midi) + " .lane-row").size() == 3; }));
	tracks.app.shell().step(std::chrono::milliseconds(0));
	const auto selected = [&](int lane) { return hasClass(elements(tracks.app, header(lane)).at(0), "selected"); };
	const auto lanes = [&]
	{
		std::vector<int> found;
		found.reserve(parts.size());
		for (const uint64_t part : parts)
			found.push_back(tracks.find("midiParts", part).at("lane").get<int>());
		return found;
	};
	// A point in a header beside its name, some dp from its top.
	const auto at = [&](int lane, int y)
	{
		const Json box = tracks.box(header(lane));
		return ui::Point{box.at("x").get<int>() + 220, box.at("y").get<int>() + y};
	};
	const auto drag = [&tracks](ui::Point from, ui::Point to, const std::vector<std::string>& modifiers = {})
	{
		tracks.app.ui().drag(std::nullopt, {"", 0, from}, {"", 0, to}, modifiers);
		tracks.app.shell().step(std::chrono::milliseconds(0));
	};
	const auto press = [&tracks](ui::Point where, const std::vector<std::string>& modifiers = {})
	{
		tracks.app.ui().click(std::nullopt, {"", 0, where}, ui::MouseButton::Left, 1, modifiers);
		tracks.app.shell().step(std::chrono::milliseconds(0));
	};

	// A click selects the lane and its track, Ctrl adds another, and a click on one of them leaves it alone.
	tracks.click(row(group) + " .track-name");
	press(at(0, 25));
	CHECK(selected(0));
	CHECK(tracks.list.selection() == std::vector<uint64_t>{midi});
	press(at(1, 25), {"ctrl"});
	CHECK(selected(0));
	CHECK(selected(1));
	CHECK(tracks.list.selection() == std::vector<uint64_t>{midi});

	// Dragging one of the selected lanes moves them together, below the last one.
	drag(at(1, 25), at(2, 35));
	REQUIRE(tracks.app.waitUntil([&] { return lanes() == std::vector<int>{1, 2, 0}; }));
	REQUIRE(tracks.app.waitUntil([&] { return !selected(0) && selected(1) && selected(2); }));
	CHECK(!hasClass(elements(tracks.app, "#track-list .drop-line").at(0), "shown"));
	// One that isn't selected moves alone.
	drag(at(0, 25), at(1, 35));
	REQUIRE(tracks.app.waitUntil([&] { return lanes() == std::vector<int>{0, 2, 1}; }));
	REQUIRE(tracks.app.waitUntil([&] { return selected(1) && !selected(2); }));
	press(at(1, 25));
	CHECK(tracks.app.call("history.get").at("steps").size() == 7); // two tracks, three parts and two moves

	// The lower edge sizes a lane, without an undo step.
	const double own = ui::g_trackHeight;
	drag(at(1, 38), at(1, 68));
	CHECK(tracks.display.laneHeight(midi, 1) == Approx(own + 30.0));
	CHECK(tracks.display.laneHeight(midi, 0) == Approx(own));
	CHECK(tracks.box(header(1)).at("height") == static_cast<int>(own) + 30);
	CHECK(tracks.box(header(2)).at("y") == tracks.box(header(1)).at("y").get<int>() + static_cast<int>(own) + 30);
	REQUIRE(tracks.app.waitUntil(
		[&] { return tracks.app.call("trackLayout.get").value("laneHeights", Json::array()).size() == 1; }));
	CHECK(tracks.app.call("history.get").at("steps").size() == 7);
	// The height goes with the lane when undo moves it back.
	tracks.app.call("history.undo");
	REQUIRE(tracks.app.waitUntil([&] { return tracks.display.laneHeight(midi, 0) == own + 30.0; }));
	CHECK(tracks.display.laneHeight(midi, 1) == Approx(own));
	tracks.app.call("history.redo");
	REQUIRE(tracks.app.waitUntil([&] { return tracks.display.laneHeight(midi, 1) == own + 30.0; }));
	tracks.app.shell().step(std::chrono::milliseconds(0));
	// With Ctrl all the track's lanes.
	drag(at(0, 38), at(0, 48), {"ctrl"});
	for (const int lane : {0, 1, 2})
		CHECK(tracks.display.laneHeight(midi, lane) == Approx(own + 10.0));
	CHECK(tracks.display.trackHeight(midi) == Approx(own));
}

TEST_CASE(
	"Create Versions from Lanes takes the selected lanes, and Create Lanes from Versions the versions (#3371)", "[ui]")
{
	Tracks tracks;
	const uint64_t midi = tracks.add({{"type", "midi"}});
	for (const int lane : {0, 1, 2})
		tracks.app.call("midiPart.add", {{"track", midi}, {"position", 0}, {"length", 1920 * 8}, {"lane", lane}});
	tracks.rows(1);
	tracks.click(row(midi) + " button[control=showLanes]");
	REQUIRE(tracks.app.waitUntil([&] { return elements(tracks.app, row(midi) + " .lane-row").size() == 3; }));
	tracks.app.shell().step(std::chrono::milliseconds(0));
	const auto versions = [&] { return tracks.track(midi).at("versions").size(); };
	const auto run = [&tracks](const char* command)
	{
		CHECK(
			elements(tracks.app, "#track-versions-submenu menuitem[command=\"" + std::string(command) + "\"]").size() ==
			1);
		tracks.app.keys().run(command, Json::object(), tracks.app.main(), nullptr);
	};
	tracks.click(row(midi) + " .lane-row[take=\"1\"] .lane-name");
	run("trackVersions.fromLanes");
	REQUIRE(tracks.app.waitUntil([&] { return versions() == 2; }));
	tracks.app.call("history.undo");
	// With none selected, all of them.
	tracks.click(row(midi) + " .track-name");
	run("trackVersions.fromLanes");
	REQUIRE(tracks.app.waitUntil([&] { return versions() == 4; }));
	run("trackVersions.toLanes");
	REQUIRE(tracks.app.waitUntil([&] { return versions() == 5; }));
	REQUIRE(tracks.app.waitUntil([&] { return elements(tracks.app, row(midi) + " .lane-row").size() == 6; }));
}

TEST_CASE("folder tracks: new folders for the selected tracks, group channels and data blocks", "[ui]")
{
	Tracks tracks;
	const uint64_t audio = tracks.add({{"type", "audio"}});
	const uint64_t other = tracks.add({{"type", "audio"}});
	const uint64_t marker = tracks.add({{"type", "marker"}});
	const uint64_t media =
		tracks.app
			.call(
				"media.add", {{"path", "/audio/loop.wav"}, {"sampleRate", 48000.0}, {"channels", 2}, {"length", 96000}})
			.at("media")
			.at("id")
			.get<uint64_t>();
	tracks.app.call("audioEvent.add",
		{{"track", other}, {"clip", tracks.app.call("clip.add", {{"media", media}}).at("clip").at("id")},
			{"position", 0}});
	tracks.rows(3);
	const Json main = tracks.app.call("project.get").at("busses")[1].at("id");

	// Move Selected Tracks to New Folder with Group Channel (reference manual p. 223): the folder takes the first
	// one's place, the marker track stays at the top level, and the tracks play through the group channel.
	tracks.click(row(other) + " .track-name");
	tracks.click(row(audio) + " .track-name", {"ctrl"});
	tracks.click(row(marker) + " .track-name", {"ctrl"});
	tracks.app.keys().run("track.moveSelectedToNewFolderWithGroupChannel", Json::object(), tracks.app.main(), nullptr);
	tracks.rows(4);
	const std::vector<uint64_t> order = tracks.order();
	const uint64_t folder = order[0];
	CHECK(order == std::vector<uint64_t>{folder, audio, other, marker});
	CHECK(tracks.track(folder).at("type") == "folder");
	const Json group = tracks.track(folder).at("channel");
	REQUIRE(group != 0);
	CHECK(tracks.channel(audio).at("output") == group);
	CHECK(tracks.channel(other).at("output") == group);
	// A folder with a group channel shows mute and solo.
	REQUIRE(tracks.app.waitUntil([&] { return elements(tracks.app, row(folder) + " button.mute").size() == 1; }));

	// The folder's lane shows the event inside it as a data block (p. 226), by ui.folderData, which the context menu
	// sets with settings.set.
	const auto blocks = [&tracks] { return tracks.display.folderData().at(0).events.size(); };
	REQUIRE(tracks.app.waitUntil([&] { return tracks.display.folderData().size() == 4 && blocks() == 1; }));
	CHECK(tracks.display.folderData().at(2).events.empty());
	CHECK(elements(tracks.app, "#folder-data-submenu [command=\"settings.set\"]").size() == 3);
	tracks.app.keys().run(
		"settings.set", {{"key", "ui.folderData"}, {"value", "hideWhenExpanded"}}, tracks.app.main(), nullptr);
	REQUIRE(tracks.app.waitUntil([&] { return blocks() == 0; }));
	tracks.list.setFolded(folder, true);
	REQUIRE(tracks.app.waitUntil([&] { return tracks.display.laneTracks().size() == 2 && blocks() == 1; }));
	tracks.list.setFolded(folder, false);

	// The context menu turns the selected folders' group channels off and on (p. 224); the one that has nothing to do
	// is disabled.
	const auto menu = [&tracks](uint64_t track, const char* command, const char* greyed)
	{
		tracks.rightClick(track);
		tracks.menuOpen();
		REQUIRE(tracks.app.waitUntil([&] { return tracks.itemDisabled(greyed) && !tracks.itemDisabled(command); }));
		tracks.choose(command);
	};
	menu(folder, "track.disableSelectedGroupChannels", "track.enableSelectedGroupChannels");
	REQUIRE(tracks.app.waitUntil([&] { return tracks.track(folder).at("channel") == 0; }));
	CHECK(tracks.channel(audio).at("output") == main);
	// Without the group channel the folder has its own Mute and Solo (#2726), but no Read.
	REQUIRE(tracks.app.waitUntil([&] { return elements(tracks.app, row(folder) + " button.read").empty(); }));
	CHECK(elements(tracks.app, row(folder) + " button.mute").size() == 1);
	menu(folder, "track.enableSelectedGroupChannels", "track.disableSelectedGroupChannels");
	REQUIRE(tracks.app.waitUntil([&] { return tracks.track(folder).at("channel") != 0; }));
	CHECK(tracks.channel(other).at("output") == tracks.track(folder).at("channel"));
	// The list shows the group channel too: its rows are built again for it, before the next click on one.
	REQUIRE(tracks.app.waitUntil([&] { return elements(tracks.app, row(folder) + " button.read").size() == 1; }));

	// Move Selected Tracks to New Folder puts one into a folder inside it, without a group channel.
	tracks.click(row(other) + " .track-name");
	tracks.app.keys().run("track.moveSelectedToNewFolder", Json::object(), tracks.app.main(), nullptr);
	tracks.rows(5);
	const auto inner = tracks.track(other).at("parent").get<uint64_t>();
	CHECK(tracks.track(inner).at("parent") == folder);
	CHECK(tracks.track(inner).at("channel") == 0);
	CHECK(tracks.channel(other).at("output") == tracks.track(folder).at("channel"));
}

TEST_CASE("Freeze/Unfreeze Selected Tracks freezes and unfreezes them, Render in Place renders them", "[ui]")
{
	Tracks tracks;
	tracks.app.call("audio.setDevice", {{"blockSize", 64}, {"inputChannels", 0}});
	const uint64_t synth =
		tracks.add({{"type", "instrument"}, {"instrument", "testSynth"}, {"timeBase", "linear"}, {"name", "Synth"}});
	const Json part = tracks.app.call("midiPart.add", {{"track", synth}, {"position", 0}, {"length", 4800}});
	tracks.app.call("note.add",
		{{"part", part.at("part").at("id")},
			{"notes", {{{"position", 0}, {"length", 100000}, {"pitch", 60}, {"velocity", 0.8}}}}});
	tracks.rows(1);
	tracks.click(row(synth) + " .track-name");

	// The engine answers nothing while it renders, on a busy machine for longer than a call to it waits: the list says
	// when it's done.
	const std::chrono::seconds rendering(60);
	const auto frozen = [&tracks, synth] { return hasClass(elements(tracks.app, row(synth)).at(0), "frozen"); };
	tracks.app.keys().run("track.freezeSelected", Json::object(), tracks.app.main(), nullptr);
	REQUIRE(tracks.app.waitUntil(frozen, rendering));
	CHECK(!tracks.track(synth).at("frozen").is_null());
	// Again, with every selected track frozen, it unfreezes them.
	tracks.app.keys().run("track.freezeSelected", Json::object(), tracks.app.main(), nullptr);
	REQUIRE(tracks.app.waitUntil([&frozen] { return !frozen(); }, rendering));
	CHECK(tracks.track(synth).at("frozen").is_null());

	tracks.app.keys().run("track.renderSelected", Json::object(), tracks.app.main(), nullptr);
	tracks.rows(2, rendering);
	const std::vector<uint64_t> order = tracks.order();
	REQUIRE(order.size() == 2);
	CHECK(tracks.track(order[1]).at("name") == "Synth (Rendered)");
	CHECK(tracks.track(order[1]).at("type") == "audio");
}

TEST_CASE("Render in Place renders the selected events and parts, else a selection range, else the tracks", "[ui]")
{
	// Reference manual pp. 1474-1477: with events or parts selected it renders them, with a range their part of it.
	Tracks tracks;
	tracks.app.call("audio.setDevice", {{"blockSize", 64}, {"inputChannels", 0}});
	const uint64_t synth =
		tracks.add({{"type", "instrument"}, {"instrument", "testSynth"}, {"timeBase", "linear"}, {"name", "Synth"}});
	const auto part = [&tracks, synth](int64_t position)
	{
		const Json added =
			tracks.app.call("midiPart.add", {{"track", synth}, {"position", position}, {"length", 4800}});
		tracks.app.call("note.add",
			{{"part", added.at("part").at("id")},
				{"notes",
					{{{"position", 0}, {"length", 1000000}, {"pitch", 60}, {"velocity", 0.8}}}}}); // to the part's end
		return added.at("part").at("id").get<uint64_t>();
	};
	part(0);
	const uint64_t second = part(9600);
	tracks.rows(1);
	tracks.click(row(synth) + " .track-name");

	// The rendered track's events, by position and length.
	const std::chrono::seconds rendering(60);
	std::vector<uint64_t> known = tracks.order();
	const auto render = [&](size_t rows)
	{
		tracks.app.keys().run("track.renderSelected", Json::object(), tracks.app.main(), nullptr);
		tracks.rows(rows, rendering);
		std::vector<std::pair<int64_t, int64_t>> events;
		const std::vector<uint64_t> order = tracks.order();
		const auto added = std::find_if(order.begin(), order.end(),
			[&known](uint64_t id) { return std::find(known.begin(), known.end(), id) == known.end(); });
		REQUIRE(added != order.end());
		const Json project = tracks.app.call("project.get");
		for (const Json& event : project.at("audioEvents"))
			if (event.at("track") == *added)
				events.emplace_back(event.at("position").get<int64_t>(), event.at("length").get<int64_t>());
		known = order;
		return events;
	};
	using Events = std::vector<std::pair<int64_t, int64_t>>;
	tracks.display.select({second});
	CHECK(render(2) == Events{{9600, 4800}});
	tracks.display.select({});
	tracks.app.keys().run("tool.rangeSelection", Json::object(), tracks.app.main(), nullptr);
	tracks.display.setRange(ui::RangeSelection{2400, 7200, {synth}});
	CHECK(render(3) == Events{{2400, 4800}});
	tracks.display.setRange(std::nullopt);
	tracks.click(row(synth) + " .track-name");
	CHECK(render(4) == Events{{0, 14400}});

	// Enabled for a selected part or a selection range without a selected track too, but not for nothing.
	const auto canRun = [&tracks](const char* command)
	{ return tracks.app.keys().canRun(command, tracks.app.main(), nullptr); };
	tracks.list.select({});
	REQUIRE(tracks.list.selection().empty());
	for (const char* command : {"track.renderSelected", "track.renderSettings"})
	{
		INFO(command);
		CHECK(!canRun(command));
		tracks.display.select({second});
		CHECK(canRun(command));
		tracks.display.select({});
		tracks.display.setRange(ui::RangeSelection{2400, 7200, {synth}});
		CHECK(canRun(command));
		tracks.display.setRange(std::nullopt);
	}

	// A part selected only on a MIDI track renders nothing, not the selected instrument track either: a selection
	// never falls back to whole tracks.
	const uint64_t midi = tracks.add({{"type", "midi"}});
	const auto midiPart = tracks.app.call("midiPart.add", {{"track", midi}, {"position", 0}, {"length", 4800}})
							  .at("part")
							  .at("id")
							  .get<uint64_t>();
	tracks.rows(5);
	REQUIRE(tracks.app.waitUntil(
		[&tracks, midiPart]
		{
			const Json& shown = tracks.display.project();
			if (!shown.is_object())
				return false;
			const Json& parts = shown.at("midiParts");
			return std::any_of(
				parts.begin(), parts.end(), [midiPart](const Json& each) { return each.at("id") == midiPart; });
		}));
	tracks.click(row(synth) + " .track-name");
	tracks.display.select({midiPart});
	const auto renders = [&tracks]
	{
		const Json log = tracks.app.call("engine.commandLog");
		return std::count_if(log.at("commands").begin(), log.at("commands").end(),
			[](const Json& each) { return each.at("command") == "track.renderInPlace"; });
	};
	const auto before = renders();
	tracks.app.keys().run("track.renderSelected", Json::object(), tracks.app.main(), nullptr);
	// What it would send goes after its settings.get, which the engine answers before this one.
	tracks.app.call("settings.get", {{"key", "render.options"}});
	tracks.app.shell().step(std::chrono::milliseconds(0));
	CHECK(renders() == before);
	CHECK(tracks.order().size() == 5);
}

TEST_CASE("The render and freeze dialogs render and freeze with their options and keep them for the next time", "[ui]")
{
	// Reference manual pp. 992, 1471-1477: the dialogs' options are saved and used for all further render operations.
	Tracks tracks;
	tracks.app.call("audio.setDevice", {{"blockSize", 64}, {"inputChannels", 0}});
	const uint64_t synth =
		tracks.add({{"type", "instrument"}, {"instrument", "testSynth"}, {"timeBase", "linear"}, {"name", "Synth"}});
	const Json part = tracks.app.call("midiPart.add", {{"track", synth}, {"position", 0}, {"length", 4800}});
	tracks.app.call("note.add",
		{{"part", part.at("part").at("id")},
			{"notes", {{{"position", 0}, {"length", 1000000}, {"pitch", 60}, {"velocity", 0.8}}}}});
	tracks.rows(1);
	tracks.click(row(synth) + " .track-name");
	// The parameters of the commands that ran, oldest first, by name.
	const auto ran = [&tracks](const char* command)
	{
		Json found = Json::array();
		const Json log = tracks.app.call("engine.commandLog");
		for (const Json& each : log.at("commands"))
			if (each.at("command") == command)
				found.push_back(each.at("parameters"));
		return found;
	};
	const auto run = [&tracks](const char* command)
	{ tracks.app.keys().run(command, Json::object(), tracks.app.main(), nullptr); };
	const auto shown = [&tracks](const char* selector)
	{ return tracks.app.waitUntil([&] { return elements(tracks.app, selector).size() == 1; }); };
	const auto choose = [&tracks](const std::string& select, const char* key)
	{
		tracks.click(select);
		tracks.app.ui().key(std::nullopt, key);
		tracks.click(select);
	};
	const auto type = [&tracks](const std::string& field, int clicks, const std::string& text)
	{
		tracks.click(field, {}, clicks);
		tracks.app.ui().key(std::nullopt, "Mod+A");
		tracks.app.ui().text(std::nullopt, text);
		if (clicks > 1) // a value field takes it with Enter
			tracks.app.ui().key(std::nullopt, "Enter");
	};
	const std::chrono::seconds rendering(60);
	// As the list shows it, which the next command reads.
	const auto frozen = [&tracks, synth] { return hasClass(elements(tracks.app, row(synth)).at(0), "frozen"); };

	// Freeze Channel Options: its Tail Size and Include Inserts for Instrument Tracks freeze, and Selected Tracks
	// (with Current Settings) freezes with them too.
	run("track.freezeSelectedSettings");
	REQUIRE(shown("#freeze-options-dialog"));
	type("#freeze-tail", 2, "2");
	tracks.click("#freeze-inserts");
	tracks.click("#freeze-options-ok");
	REQUIRE(tracks.app.waitUntil(frozen, rendering));
	const Json freeze = {{"tracks", {synth}}, {"tail", 2.0}, {"includeInserts", false}};
	CHECK(ran("track.freeze").back() == freeze);
	CHECK(tracks.app.call("settings.get", {{"key", "render.freezeTail"}}).at("value") == 2.0);
	CHECK(tracks.app.call("settings.get", {{"key", "render.freezeInserts"}}).at("value") == false);
	// Every one frozen: Unfreeze Channel Options (p. 993), Keep Freeze Files at first. Its Delete Freeze Files
	// unfreezes, and Selected Tracks (with Current Settings) unfreezes with it too.
	run("track.freezeSelectedSettings");
	REQUIRE(shown("#unfreeze-options-dialog"));
	CHECK(elements(tracks.app, "#unfreeze-keep").at(0).at("attributes").contains("checked"));
	tracks.click("#unfreeze-delete");
	tracks.click("#unfreeze-options-ok");
	REQUIRE(tracks.app.waitUntil([&frozen] { return !frozen(); }));
	const Json unfreeze = {{"tracks", {synth}}, {"deleteFiles", true}};
	CHECK(ran("track.unfreeze").back() == unfreeze);
	CHECK(tracks.app.call("settings.get", {{"key", "render.deleteFreezeFiles"}}).at("value") == true);
	run("track.freezeSelected");
	REQUIRE(tracks.app.waitUntil(frozen, rendering));
	CHECK(ran("track.freeze").back() == freeze);
	run("track.freezeSelected");
	REQUIRE(tracks.app.waitUntil([&frozen] { return !frozen(); }));
	CHECK(ran("track.unfreeze").back() == unfreeze);

	// Render Tracks, for the selected track: its options render and are saved.
	run("track.renderSettings");
	REQUIRE(shown("#render-settings-dialog"));
	CHECK(elements(tracks.app, "#render-settings-title").at(0).at("text") == "Render Tracks");
	choose("#render-mode", "Up");
	choose("#render-format", "Down");
	choose("#render-source", "Down");
	choose("#render-tail-mode", "Up"); // Seconds
	type("#render-tail", 2, "1");
	tracks.click("#render-custom-name");
	type("#render-name", 1, "Bounce");
	tracks.click("#render-settings-render");
	tracks.rows(2, rendering);
	const Json options = {{"mode", "blockEvents"}, {"processing", "channelSettings"}, {"tail", 1.0},
		{"sampleFormat", "float64"}, {"sourceTracks", "mute"}, {"hideSourceTracks", false}, {"name", "Bounce"}};
	CHECK(tracks.app.call("settings.get", {{"key", "render.options"}}).at("value") == options);
	Json expected = options;
	expected["tracks"] = Json::array({synth});
	CHECK(ran("track.renderInPlace").back() == expected);
	REQUIRE(tracks.app.waitUntil([&] { return tracks.channel(synth).at("mute") == true; }));

	// Render Selection, for a selected part, opens with them, without Source Tracks and Hide Source Tracks: a
	// selection leaves its tracks as they are, with the current settings too. Mute Source Events mutes the part.
	tracks.app.call("channel.set", {{"channel", tracks.track(synth).at("channel")}, {"mute", false}});
	tracks.click(row(synth) + " .track-name");
	tracks.display.select({part.at("part").at("id").get<uint64_t>()});
	run("track.renderSettings");
	REQUIRE(shown("#render-settings-dialog"));
	CHECK(elements(tracks.app, "#render-settings-title").at(0).at("text") == "Render Selection");
	CHECK(elements(tracks.app, "#render-source").empty());
	CHECK(elements(tracks.app, "#render-hide").empty());
	choose("#render-source-events", "Down");
	tracks.click("#render-settings-render");
	tracks.rows(3, rendering);
	Json saved = options;
	saved["sourceEvents"] = "mute";
	expected = saved;
	expected.erase("sourceTracks");
	expected.erase("hideSourceTracks");
	expected["tracks"] = Json::array({synth});
	expected["events"] = Json::array({part.at("part").at("id")});
	CHECK(ran("track.renderInPlace").back() == expected);
	CHECK(tracks.app.call("settings.get", {{"key", "render.options"}}).at("value") == saved);
	const auto partMuted = [&tracks, &part]
	{
		const Json state = tracks.app.call("project.get");
		for (const Json& each : state.at("midiParts"))
			if (each.at("id") == part.at("part").at("id"))
				return each.at("mute").get<bool>();
		return false;
	};
	CHECK(partMuted());
	tracks.app.call("event.set", {{"events", {part.at("part").at("id")}}, {"mute", false}});
	run("track.renderSelected");
	tracks.rows(4, rendering);
	CHECK(ran("track.renderInPlace").back() == expected);
	CHECK(tracks.channel(synth).at("mute") == false);

	// Render Selection of a range has Source Events too: Mute Source Events mutes what the range reaches into.
	tracks.app.call("event.set", {{"events", {part.at("part").at("id")}}, {"mute", false}});
	tracks.display.select({});
	run("tool.rangeSelection");
	tracks.display.setRange(ui::RangeSelection{2400, 7200, {synth}});
	run("track.renderSettings");
	REQUIRE(shown("#render-settings-dialog"));
	CHECK(elements(tracks.app, "#render-settings-title").at(0).at("text") == "Render Selection");
	CHECK(elements(tracks.app, "#render-source-events").at(0).at("value") == "mute");
	tracks.click("#render-settings-render");
	tracks.rows(5, rendering);
	expected.erase("events");
	expected["start"] = 2400;
	expected["end"] = 7200;
	CHECK(ran("track.renderInPlace").back() == expected);
	CHECK(partMuted());
}

TEST_CASE("The render dialog's Tail Mode, File Path and Mix down to One Audio File reach the render (#760)", "[ui]")
{
	// Reference manual pp. 1473, 1476: the tail in bars and beats, a folder of its own, and one file of several
	// tracks, which is there only for several tracks and renders them only while they don't render dry.
	Tracks tracks;
	tracks.app.call("audio.setDevice", {{"blockSize", 64}, {"inputChannels", 0}});
	std::vector<uint64_t> synths;
	for (const char* name : {"One", "Two"})
	{
		synths.push_back(
			tracks.add({{"type", "instrument"}, {"instrument", "testSynth"}, {"timeBase", "linear"}, {"name", name}}));
		const Json part =
			tracks.app.call("midiPart.add", {{"track", synths.back()}, {"position", 0}, {"length", 4800}});
		tracks.app.call("note.add",
			{{"part", part.at("part").at("id")},
				{"notes", {{{"position", 0}, {"length", 100000}, {"pitch", 60}, {"velocity", 0.8}}}}});
	}
	tracks.rows(2);
	const auto ran = [&tracks]
	{
		Json found = Json::array();
		const Json log = tracks.app.call("engine.commandLog");
		for (const Json& each : log.at("commands"))
			if (each.at("command") == "track.renderInPlace")
				found.push_back(each.at("parameters"));
		return found;
	};
	const auto run = [&tracks](const char* command)
	{ tracks.app.keys().run(command, Json::object(), tracks.app.main(), nullptr); };
	const auto shown = [&tracks](const char* selector)
	{ return tracks.app.waitUntil([&] { return elements(tracks.app, selector).size() == 1; }); };
	const auto choose = [&tracks](const char* select, const char* key, int times)
	{
		tracks.click(select);
		for (int i = 0; i < times; ++i)
			tracks.app.ui().key(std::nullopt, key);
		tracks.click(select);
	};
	const auto tail = [&tracks](const char* text)
	{
		tracks.click("#render-tail", {}, 2);
		tracks.app.ui().key(std::nullopt, "Mod+A");
		tracks.app.ui().text(std::nullopt, text);
		tracks.app.ui().key(std::nullopt, "Enter");
		tracks.app.shell().step(std::chrono::milliseconds(0));
		return std::stod(elements(tracks.app, "#render-tail").at(0).at("attributes").at("value").get<std::string>());
	};
	const auto disabled = [&tracks]
	{ return elements(tracks.app, "#render-mixdown").at(0).value("attributes", Json::object()).contains("disabled"); };
	const std::chrono::seconds rendering(60);
	const gnubase::test::TempDir folder;

	// Tail Mode is Off at first; Bars & Beats takes at most 16 bars, track.renderInPlace's limit.
	tracks.list.select(synths);
	run("track.renderSettings");
	REQUIRE(shown("#render-settings-dialog"));
	CHECK(elements(tracks.app, "#render-tail-mode").at(0).at("value") == "off");
	CHECK(tail("30") == 30.0);
	choose("#render-tail-mode", "Up", 2); // Bars & Beats
	CHECK(
		std::stod(elements(tracks.app, "#render-tail").at(0).at("attributes").at("value").get<std::string>()) == 16.0);
	CHECK(tail("20") == 16.0);
	CHECK(tail("2") == 2.0);
	// Nothing mixes down under Dry (p. 280).
	CHECK(!disabled());
	choose("#render-processing", "Up", 1); // Dry
	CHECK(disabled());
	choose("#render-processing", "Down", 1); // Channel Settings
	CHECK(!disabled());
	tracks.click("#render-folder-choose");
	REQUIRE(tracks.app.waitUntil([&tracks] { return tracks.app.shell().fileDialogs().size() == 1; }));
	const auto [dialog, chooser] = *tracks.app.shell().fileDialogs().begin();
	CHECK(chooser.kind == ui::FileDialogKind::Folder);
	tracks.app.shell().answerFileDialog(dialog, {folder.path()});
	REQUIRE(tracks.app.waitUntil(
		[&] { return elements(tracks.app, "#render-folder").at(0).at("value") == folder.path().u8string(); }));
	tracks.click("#render-mixdown");
	tracks.click("#render-settings-render");
	tracks.rows(3, rendering);
	const Json options = {{"mode", "oneEvent"}, {"processing", "channelSettings"}, {"sampleFormat", "float32"},
		{"sourceTracks", "keep"}, {"hideSourceTracks", false}, {"tailBars", 2.0}, {"folder", folder.path().u8string()},
		{"mixdown", true}};
	CHECK(tracks.app.call("settings.get", {{"key", "render.options"}}).at("value") == options);
	Json expected = options;
	expected.erase("mode"); // a mixdown is one event
	expected["tracks"] = synths;
	CHECK(ran().back() == expected);
	CHECK(std::filesystem::exists(folder.path() / "Mixdown.wav"));

	// One track has nothing to mix down with, in the dialog nor with the current settings.
	tracks.list.select({synths.front()});
	run("track.renderSettings");
	REQUIRE(shown("#render-settings-dialog"));
	CHECK(elements(tracks.app, "#render-mixdown").empty());
	CHECK(elements(tracks.app, "#render-folder").at(0).at("value") == folder.path().u8string());
	tracks.click("#render-settings-render");
	tracks.rows(4, rendering);
	expected = options;
	expected["tracks"] = Json::array({synths.front()});
	expected.erase("mixdown");
	CHECK(ran().back() == expected);
	CHECK(tracks.app.call("settings.get", {{"key", "render.options"}}).at("value") == options);

	// Off renders without the saved tail.
	tracks.list.select({synths.front()});
	run("track.renderSettings");
	REQUIRE(shown("#render-settings-dialog"));
	CHECK(elements(tracks.app, "#render-tail-mode").at(0).at("value") == "bars");
	choose("#render-tail-mode", "Down", 2); // Off
	tracks.click("#render-settings-render");
	tracks.rows(5, rendering);
	CHECK(!ran().back().contains("tail"));
	CHECK(!ran().back().contains("tailBars"));
	CHECK(!tracks.app.call("settings.get", {{"key", "render.options"}}).at("value").contains("tailBars"));

	// The dialog listens to its button and options: a new track list closes it, and nothing listens to the old one.
	tracks.list.select({synths.front()});
	run("track.renderSettings");
	REQUIRE(shown("#render-settings-dialog"));
	tracks.app.appUi().showProject();
	for (int i = 0; i < 3; ++i)
		tracks.app.shell().step(std::chrono::milliseconds(0));
	CHECK(elements(tracks.app, "#render-settings-dialog").empty());
}

TEST_CASE("the themes draw the rows in their tracks' colors: a strip, the selected row lit and outlined, folders "
		  "tinted",
	"[ui]")
{
	// #1314, #3365: the color strip a short bar at the row's left, the
	// selected row lit in its track's color with an outline in it, and folder rows tinted in the folder's color, all
	// from the .track-color strip that code gives the track's color; a track without a color keeps the theme's
	// selection. Every theme draws them alike.
	test::UiApp app({1000, 680});
	app.call("settings.set", {{"key", "editing.recordSelectedMidi"}, {"value", false}}); // the colors, not Record
	app.appUi().showProject();
	app.setDpRatio(1.0F);
	const auto add = [&app](const Json& parameters)
	{ return app.call("track.add", parameters).at("track").at("id").get<uint64_t>(); };
	const uint64_t folder = add({{"type", "folder"}, {"name", "Band"}, {"color", "#3a6ff0"}});
	const uint64_t drums = add({{"type", "midi"}, {"name", "Drums"}, {"color", "#e12ad8"}, {"parent", folder}});
	add({{"type", "audio"}, {"name", "Bass"}, {"color", "#24c1e0"}, {"parent", folder}});
	const uint64_t lead = add({{"type", "midi"}, {"name", "Lead"}, {"color", "#8a4dff"}});
	const uint64_t plain = add({{"type", "audio"}, {"name", "Vocals"}});
	ui::TrackList& list = *app.appUi().trackList();
	const auto row = [](uint64_t track) { return ".track-list listitem[value=\"" + std::to_string(track) + "\"]"; };
	const auto box = [&app](const std::string& selector)
	{
		const Json found = app.ui().dom(std::nullopt, selector, 0).at("elements");
		REQUIRE(found.size() == 1);
		return found.at(0).at("box");
	};
	const auto width = [&box](const std::string& selector) { return box(selector).at("width").get<double>(); };
	const auto settle = [&app]
	{
		app.shell().step(std::chrono::milliseconds(0));
		app.shell().step(std::chrono::milliseconds(0));
	};
	REQUIRE(app.waitUntil(
		[&]
		{
			list.select({lead}); // until the list has the track
			return list.selection() == std::vector<uint64_t>{lead} &&
				app.ui().dom(std::nullopt, ".track-list listitem", 0).at("elements").size() == 5;
		}));
	settle();

	// The selected row and the folder's: the color over the whole row, under the name and the controls.
	CHECK(std::abs(width(row(lead) + " .track-color") - width(row(lead))) <= 1.0);
	CHECK(std::abs(width(row(folder) + " .track-color") - width(row(folder))) <= 1.0);
	// The other rows: a bar at the left, a track without a color none.
	const double strip = width(row(drums) + " .track-color");
	CHECK(strip >= 4.0);
	CHECK(strip <= 8.0);
	const auto attributes = [&app, &row](uint64_t track)
	{
		return app.ui()
			.dom(std::nullopt, row(track) + " .track-color", 0)
			.at("elements")
			.at(0)
			.value("attributes", Json::object());
	};
	CHECK(!attributes(plain).contains("color"));

	// The track list as it looks, cut from the window.
	const ui::Image window = app.screenshot("track-list-rows-window", {1000, 680});
	const Json area = box(".track-list .track-rows");
	const int x = area.at("x").get<int>();
	const int y = area.at("y").get<int>();
	const int w = area.at("width").get<int>();
	const int h = std::min(area.at("height").get<int>(), 5 * 44);
	REQUIRE(x >= 0);
	REQUIRE(y >= 0);
	REQUIRE(x + w <= window.width);
	REQUIRE(y + h <= window.height);
	ui::Image rows{w, h, {}};
	for (int line = y; line < y + h; ++line)
	{
		const auto begin = window.pixels.begin() + (((static_cast<std::ptrdiff_t>(line) * window.width) + x) * 4);
		rows.pixels.insert(rows.pixels.end(), begin, begin + (static_cast<std::ptrdiff_t>(w) * 4));
	}
	test::UiApp::checkGolden("track-list-rows", rows, 300); // 140 pixels beside the meters on lavapipe

	// The colored rows' skins, a selected folder row where the selected skin wins, and the hover skins.
	const auto findElement = [&app](const std::string& selector) -> Rml::Element*
	{
		Rml::Context& context = app.main().context();
		for (int i = 0; i < context.GetNumDocuments(); ++i)
			if (auto* element = context.GetDocument(i)->QuerySelector(selector))
				return element;
		return nullptr;
	};
	const auto decorator = [&findElement](const std::string& selector)
	{
		Rml::Element* element = findElement(selector);
		REQUIRE(element != nullptr);
		const Rml::Property* property = element->GetProperty("decorator");
		return property != nullptr ? property->ToString() : std::string();
	};
	CHECK(decorator(row(folder) + " .track-color").find("track-row-folder.svg") != std::string::npos);
	CHECK(decorator(row(lead) + " .track-color").find("track-row-selected.svg") != std::string::npos);
	app.ui().move(std::nullopt, {row(folder) + " .track-name", 0, std::nullopt});
	settle();
	CHECK(decorator(row(folder) + " .track-color").find("track-row-folder-hover.svg") != std::string::npos);
	app.ui().move(std::nullopt, {row(lead) + " .track-name", 0, std::nullopt});
	settle();
	CHECK(decorator(row(lead) + " .track-color").find("track-row-selected-hover.svg") != std::string::npos);
	app.ui().move(std::nullopt, {"#track-list .track-list-header", 0, std::nullopt});
	settle();
	list.select({folder});
	REQUIRE(app.waitUntil([&] { return list.selection() == std::vector<uint64_t>{folder}; }));
	settle();
	CHECK(decorator(row(folder) + " .track-color").find("track-row-selected.svg") != std::string::npos);
	CHECK(decorator(row(folder) + " .track-color").find("track-row-folder.svg") == std::string::npos);
	list.select({lead});
	REQUIRE(app.waitUntil([&] { return list.selection() == std::vector<uint64_t>{lead}; }));
	settle();

	// A folder row deep in the list, below the open list, puts its toggle under an option: a narrow name column
	// brings its toggle to the controls' column.
	// Five levels: the list's options start right of a toggle that four levels of indent put left of them.
	uint64_t deep = add({{"type", "folder"}, {"name", "Deep 0"}});
	for (int level = 1; level <= 5; ++level)
		deep = add({{"type", "folder"}, {"name", "Deep " + std::to_string(level)}, {"parent", deep}});
	add({{"type", "audio"}, {"name", "Deep leaf"}, {"parent", deep}});
	REQUIRE(app.waitUntil(
		[&] { return app.ui().dom(std::nullopt, ".track-list listitem", 0).at("elements").size() == 12; }));
	app.call("settings.set", {{"key", "ui.trackWidths"}, {"value", {{"name", 20}}}});
	REQUIRE(app.waitUntil([&] { return box(row(drums) + " .track-name").at("width") == 20; }));
	settle();

	// A drop-down list in a row's controls opens over the rows below it: no row keeps it under the next ones, for the
	// eye or the mouse. It goes first so it opens at the controls' column, over the folder toggles below.
	Json controls = app.call("settings.get", {{"key", "ui.trackControls"}}).at("value");
	controls["midi"].insert(controls["midi"].begin(), "midiChannel");
	app.call("settings.set", {{"key", "ui.trackControls"}, {"value", controls}});
	const std::string channel = row(drums) + " select[control=midiChannel]";
	REQUIRE(app.waitUntil([&] { return app.ui().dom(std::nullopt, channel, 0).at("elements").size() == 1; }));
	settle();
	Rml::Context& context = app.main().context();
	Rml::ElementFormControlSelect* select = nullptr;
	for (int i = 0; select == nullptr && i < context.GetNumDocuments(); ++i)
		select = dynamic_cast<Rml::ElementFormControlSelect*>(context.GetDocument(i)->QuerySelector(channel));
	REQUIRE(select != nullptr);
	app.ui().click(std::nullopt, {channel, 0, std::nullopt}, ui::MouseButton::Left, 1, {});
	settle();
	REQUIRE(select->IsSelectBoxVisible());
	// An option over another row, measured in the context's pixels as hit testing is; the list opens below the select,
	// or above it where the window has no room below.
	Rml::Element* drumsRow = select;
	while (drumsRow != nullptr && drumsRow->GetTagName() != "listitem")
		drumsRow = drumsRow->GetParentNode();
	REQUIRE(drumsRow != nullptr);
	REQUIRE(drumsRow->GetParentNode() != nullptr);
	const auto middleOf = [](Rml::Element& element)
	{
		return element.GetAbsoluteOffset(Rml::BoxArea::Border) +
			(element.GetBox().GetSize(Rml::BoxArea::Border) / 2.0F);
	};
	const auto inside = [](Rml::Element& element, Rml::Vector2f point)
	{
		const Rml::Vector2f from = element.GetAbsoluteOffset(Rml::BoxArea::Border);
		const Rml::Vector2f to = from + element.GetBox().GetSize(Rml::BoxArea::Border);
		return point.x >= from.x && point.x < to.x && point.y >= from.y && point.y < to.y;
	};
	// RmlUi lays an open list out when it draws it, and the shell doesn't draw a hidden window on every step everywhere
	// (Linux CI): a screenshot draws it.
	const auto keepOpen = [&]
	{
		context.Update();
		app.screenshot("rows-select-open", {200, 200});
	};
	const auto overAnotherRow = [&]() -> Rml::Element*
	{
		keepOpen();
		const Rml::Element* rows = drumsRow->GetParentNode();
		for (int i = 0; i < select->GetNumOptions(); ++i)
		{
			const Rml::Vector2f middle = middleOf(*select->GetOption(i));
			for (int r = 0; r < rows->GetNumChildren(); ++r)
			{
				Rml::Element* other = rows->GetChild(r);
				if (other != drumsRow && other->GetTagName() == "listitem" && inside(*other, middle))
					return select->GetOption(i);
			}
		}
		return nullptr;
	};
	Rml::Element* option = nullptr;
	const bool found = app.waitUntil(
		[&]
		{
			option = overAnotherRow();
			return option != nullptr;
		});
	INFO("list open " << select->IsSelectBoxVisible() << ", options " << select->GetNumOptions() << ", the row at "
					  << drumsRow->GetAbsoluteOffset().y << " " << drumsRow->GetBox().GetSize().y
					  << " px high, the first option at "
					  << (select->GetNumOptions() > 0 ? select->GetOption(0)->GetAbsoluteOffset().y : -1.0F));
	REQUIRE(found);
	REQUIRE(option != nullptr);
	keepOpen();
	const Rml::Vector2f middle = middleOf(*option);
	const Rml::Element* hit = context.GetElementAtPoint(middle);
	while (hit != nullptr && hit != option)
		hit = hit->GetParentNode();
	CHECK(hit == option);
	// The folder toggle under the open list stays under it: an option over the toggle takes the mouse.
	Rml::Element* folderToggle = findElement(row(deep) + " .tree-toggle");
	REQUIRE(folderToggle != nullptr);
	const auto optionOverToggle = [&]() -> std::pair<Rml::Element*, Rml::Vector2f>
	{
		keepOpen();
		const Rml::Vector2f toggleFrom = folderToggle->GetAbsoluteOffset(Rml::BoxArea::Border);
		const Rml::Vector2f toggleTo = toggleFrom + folderToggle->GetBox().GetSize(Rml::BoxArea::Border);
		for (int i = 0; i < select->GetNumOptions(); ++i)
		{
			Rml::Element* candidate = select->GetOption(i);
			const Rml::Vector2f from = candidate->GetAbsoluteOffset(Rml::BoxArea::Border);
			const Rml::Vector2f to = from + candidate->GetBox().GetSize(Rml::BoxArea::Border);
			const Rml::Vector2f low{std::max(from.x, toggleFrom.x), std::max(from.y, toggleFrom.y)};
			const Rml::Vector2f high{std::min(to.x, toggleTo.x), std::min(to.y, toggleTo.y)};
			if (low.x < high.x && low.y < high.y)
				return {candidate, (low + high) / 2.0F};
		}
		return {nullptr, {}};
	};
	Rml::Element* covered = nullptr;
	Rml::Vector2f coveredAt;
	const bool overlapped = app.waitUntil(
		[&]
		{
			std::tie(covered, coveredAt) = optionOverToggle();
			return covered != nullptr;
		});
	INFO("folder toggle at " << folderToggle->GetAbsoluteOffset(Rml::BoxArea::Border).x << " "
							 << folderToggle->GetAbsoluteOffset(Rml::BoxArea::Border).y << " "
							 << folderToggle->GetBox().GetSize(Rml::BoxArea::Border).x << " x "
							 << folderToggle->GetBox().GetSize(Rml::BoxArea::Border).y);
	REQUIRE(overlapped);
	REQUIRE(covered != nullptr);
	keepOpen();
	const Rml::Element* coveredHit = context.GetElementAtPoint(coveredAt);
	while (coveredHit != nullptr && coveredHit != covered)
		coveredHit = coveredHit->GetParentNode();
	CHECK(coveredHit == covered);
	select->CancelSelectBox();
	settle();

	// Every theme draws the rows alike (#3365).
	std::vector<std::string> themes = test::themes(GNUBASE_RESOURCES_DIR);
	themes.emplace_back(ui::g_defaultTheme);
	for (const std::string& theme : themes)
	{
		INFO("theme " << theme);
		app.call("settings.set", {{"key", "ui.theme"}, {"value", theme}});
		REQUIRE(app.waitUntil([&app, &theme] { return app.shell().theme() == theme; }));
		settle();
		CHECK(std::abs(width(row(drums) + " .track-color") - strip) <= 1.0);
		CHECK(std::abs(width(row(lead) + " .track-color") - width(row(lead))) <= 1.0);
		CHECK(std::abs(width(row(folder) + " .track-color") - width(row(folder))) <= 1.0);
		CHECK(box(row(drums) + " button.mute").at("width").get<double>() == 20.0);
		CHECK(box(row(drums) + " button.mute").at("height").get<double>() == 18.0);
	}

	// At twice the dp ratio: the bar twice as wide, the selected row's color still across it.
	app.setDpRatio(2.0F);
	settle();
	CHECK(std::abs(width(row(drums) + " .track-color") - (2 * strip)) <= 1.0);
	CHECK(std::abs(width(row(lead) + " .track-color") - width(row(lead))) <= 1.0);
	app.setDpRatio(1.0F);
	settle();

	// The selected track's color taken away: the theme's selection again, and a strip of no color.
	app.call("track.set", {{"track", lead}, {"color", nullptr}});
	REQUIRE(app.waitUntil([&] { return !attributes(lead).contains("color"); }));
	settle();
	CHECK(width(row(lead) + " .track-color") <= 8.0);
}

TEST_CASE("the signature track's Lock in the track list locks its time signature events", "[ui]")
{
	Tracks tracks;
	const uint64_t signature = tracks.add({{"type", "signature"}});
	tracks.rows(1);
	const std::string lock = row(signature) + " button[control=signatureLock]";
	REQUIRE(elements(tracks.app, lock).size() == 1);
	tracks.click(lock);
	REQUIRE(tracks.app.waitUntil([&] { return tracks.track(signature).value("lock", false); }));
	CHECK(!engine::Client(tracks.app.engine())
			.call("signature.add", {{"bar", 2}, {"numerator", 3}, {"denominator", 4}})
			.ok());
	REQUIRE(tracks.app.waitUntil([&] { return !elements(tracks.app, lock + ".checked").empty(); }));
	tracks.click(lock);
	REQUIRE(tracks.app.waitUntil([&] { return !tracks.track(signature).value("lock", true); }));
}

TEST_CASE("the tempo track's Lock in the track list locks its tempo events", "[ui]")
{
	Tracks tracks;
	const uint64_t tempo = tracks.add({{"type", "tempo"}});
	tracks.rows(1);
	const std::string lock = row(tempo) + " button[control=tempoLock]";
	REQUIRE(elements(tracks.app, lock).size() == 1);
	tracks.click(lock);
	REQUIRE(tracks.app.waitUntil([&] { return tracks.track(tempo).value("lock", false); }));
	CHECK(!engine::Client(tracks.app.engine()).call("tempo.add", {{"position", 3840}, {"bpm", 90.0}}).ok());
	REQUIRE(tracks.app.waitUntil([&] { return !elements(tracks.app, lock + ".checked").empty(); }));
	tracks.click(lock);
	REQUIRE(tracks.app.waitUntil([&] { return !tracks.track(tempo).value("lock", true); }));
}

TEST_CASE("the signature track's options in the track list open the Process Bars dialog", "[ui]")
{
	Tracks tracks;
	const uint64_t signature = tracks.add({{"type", "signature"}});
	tracks.rows(1);
	// Signature Track Options (reference manual pp. 163-164): its name, the click pattern options and Show Click
	// Patterns (signaturetrack_ui_tests.cpp), then Process Bars Dialog.
	const std::string options = row(signature) + " select[control=signatureOptions]";
	REQUIRE(tracks.app.waitUntil([&] { return test::selectOptions(tracks.app, options).size() == 7; }));
	CHECK(test::selectOptions(tracks.app, options).at(6).at("value") == "processBars");
	CHECK(elements(tracks.app, "#process-bars-dialog").empty());
	tracks.click(options);
	for (int i = 0; i < 6; ++i)
		tracks.app.ui().key(std::nullopt, "Down");
	tracks.click(options);
	REQUIRE(tracks.app.waitUntil([&] { return !elements(tracks.app, "#process-bars-dialog").empty(); }));
	// The list's value is its name's again, so that choosing the option again opens the dialog again.
	CHECK(elements(tracks.app, options).at(0).at("attributes").value("value", "x").empty());
}

TEST_CASE("the track list offers Output Routing for MIDI tracks only", "[ui]")
{
	Tracks tracks;
	const uint64_t midi = tracks.add({{"type", "midi"}});
	tracks.rows(1);
	tracks.click("#track-controls-settings");
	REQUIRE(tracks.app.waitUntil([&] { return !elements(tracks.app, "#track-controls-dialog").empty(); }));
	CHECK(elements(tracks.app, "#hidden-controls > [value=output]").empty());
	tracks.click("#controls-types > [value=instrument]");
	CHECK(elements(tracks.app, "#hidden-controls > [value=output]").empty());
	tracks.click("#controls-types > [value=midi]");
	REQUIRE(elements(tracks.app, "#hidden-controls > [value=output]").size() == 1);
	tracks.click("#hidden-controls > [value=output]");
	tracks.click("#controls-add");
	tracks.click("#controls-ok");
	REQUIRE(
		tracks.app.waitUntil([&] { return elements(tracks.app, row(midi) + " select[control=output]").size() == 1; }));
}

TEST_CASE("the track list chooses MIDI output ports and devices with Shift+Alt routing", "[ui]")
{
	auto backend = std::make_unique<midi::DummyBackend>();
	backend->addLoopback("Synth");
	backend->addLoopback("Hidden");
	midi::DummyBackend& dummy = *backend;
	std::vector<std::unique_ptr<midi::Backend>> backends;
	backends.push_back(std::move(backend));
	Tracks tracks(std::move(backends));
	auto& app = tracks.app;
	app.call("midi.setPort", {{"id", "Synth"}, {"input", false}, {"showAs", "Stage <Synth>"}});
	app.call("midi.setPort", {{"id", "Hidden"}, {"input", false}, {"visible", false}});
	const Json device = app.call("midiDevice.install", {{"name", "Rack"}, {"template", "gm"}}).at("device");
	app.call("midiDevice.set", {{"name", "Rack"}, {"banks", device.at("banks")}, {"output", "dummy/out/Synth"}});
	const uint64_t first = tracks.add({{"type", "midi"}});
	const uint64_t second = tracks.add({{"type", "midi"}});
	const uint64_t instrument = tracks.add({{"type", "instrument"}, {"name", "Keys"}});
	const uint64_t audio = tracks.add({{"type", "audio"}});
	tracks.rows(4);
	Json controls = app.call("settings.get", {{"key", "ui.trackControls"}}).at("value");
	controls["midi"] = {"output", "program"};
	app.call("settings.set", {{"key", "ui.trackControls"}, {"value", controls}});
	// The channels are compared whole: the selection isn't to record-enable them.
	app.call("settings.set", {{"key", "editing.recordSelectedMidi"}, {"value", false}});
	const std::string output = row(first) + " select[control=output]";
	const auto shows = [&](const std::string& value)
	{
		const Json options = test::selectOptions(app, output);
		return std::any_of(options.begin(), options.end(),
			[&](const Json& option) { return option.at("value") == value && option.at("selected").get<bool>(); });
	};
	REQUIRE(app.waitUntil([&] { return shows("0"); }));
	const Json options = test::selectOptions(app, output);
	CHECK(std::none_of(
		options.begin(), options.end(), [](const Json& option) { return option.at("value") == "dummy/out/Hidden"; }));
	tracks.list.select({first, second, instrument, audio});
	const Json instrumentBefore = tracks.channel(instrument);
	const Json audioBefore = tracks.channel(audio);
	tracks.chooseOutput(output, "dummy/out/Synth");
	REQUIRE(app.waitUntil([&] { return tracks.channel(first).at("midiPort") == "dummy/out/Synth"; }));
	CHECK(tracks.channel(second).at("midiPort").get<std::string>().empty());
	REQUIRE(app.waitUntil([&] { return shows("dummy/out/Synth"); }));
	CHECK(test::selectedOption(app, output) == "Stage <Synth>");
	const Json before = app.call("history.get").at("position");
	tracks.chooseOutput(output, "device:Rack", {"shift", "alt"});
	REQUIRE(app.waitUntil([&] { return tracks.channel(second).at("device") == "Rack"; }));
	CHECK(tracks.channel(first).at("midiPort").get<std::string>().empty());
	CHECK(tracks.channel(first).at("output") == 0);
	CHECK(tracks.channel(instrument) == instrumentBefore);
	CHECK(tracks.channel(audio) == audioBefore);
	CHECK(app.call("history.get").at("position").get<int64_t>() == before.get<int64_t>() + 1);
	REQUIRE(app.waitUntil([&] { return shows("device:Rack"); }));
	CHECK(test::selectOptions(app, row(first) + " select[control=program]").size() > 128);
	app.call("history.undo");
	REQUIRE(app.waitUntil([&] { return shows("dummy/out/Synth"); }));
	CHECK(tracks.channel(second).at("device").get<std::string>().empty());
	// Reselecting the current port still routes the other selected MIDI track, in one undo step.
	tracks.chooseOutput(output, "dummy/out/Synth", {"shift", "alt"});
	REQUIRE(app.waitUntil([&] { return tracks.channel(second).at("midiPort") == "dummy/out/Synth"; }));
	app.call("history.undo");
	REQUIRE(app.waitUntil([&] { return tracks.channel(second).at("midiPort").get<std::string>().empty(); }));
	dummy.removeLoopback("Synth");
	app.call("midi.refresh");
	REQUIRE(app.waitUntil([&] { return test::selectedOption(app, output).find("unavailable") != std::string::npos; }));
	dummy.addLoopback("Synth");
	app.call("midi.refresh");
	REQUIRE(app.waitUntil([&] { return test::selectedOption(app, output) == "Stage <Synth>"; }));
	tracks.chooseOutput(output, tracks.channel(instrument).at("id").dump());
	REQUIRE(app.waitUntil([&] { return tracks.channel(first).at("output") == tracks.channel(instrument).at("id"); }));
	tracks.chooseOutput(output, "device:Rack");
	REQUIRE(app.waitUntil([&] { return shows("device:Rack"); }));
	app.call("midiDevice.remove", {{"name", "Rack"}});
	REQUIRE(app.waitUntil([&] { return test::selectedOption(app, output) == "Rack (not installed)"; }));
	tracks.chooseOutput(output, "0");
	REQUIRE(app.waitUntil([&] { return shows("0"); }));
	CHECK(tracks.channel(first).at("device").get<std::string>().empty());
	CHECK(tracks.channel(first).at("midiPort").get<std::string>().empty());
	CHECK(tracks.channel(first).at("output") == 0);
	// As in the mixer, using an unselected row's routing list changes only that row, even with Shift+Alt.
	std::vector<uint64_t> selected;
	SECTION("Shift+Alt in an unselected row with no MIDI track selected")
	{
		selected = {instrument, audio};
	}
	SECTION("Shift+Alt in an unselected row with another MIDI track selected")
	{
		selected = {second, instrument, audio};
	}
	tracks.list.select(selected);
	const Json firstBefore = tracks.channel(first);
	const Json secondBefore = tracks.channel(second);
	const auto position = app.call("history.get").at("position").get<int64_t>();
	tracks.chooseOutput(output, "dummy/out/Synth", {"shift", "alt"});
	REQUIRE(app.waitUntil([&] { return tracks.channel(first).at("midiPort") == "dummy/out/Synth"; }));
	REQUIRE(app.waitUntil([&] { return shows("dummy/out/Synth"); }));
	CHECK(test::selectedOption(app, output) == "Stage <Synth>");
	CHECK(tracks.channel(second) == secondBefore);
	CHECK(tracks.channel(instrument) == instrumentBefore);
	CHECK(tracks.channel(audio) == audioBefore);
	CHECK(tracks.list.selection() == selected);
	CHECK(app.call("history.get").at("position").get<int64_t>() == position + 1);
	app.call("history.undo");
	REQUIRE(app.waitUntil([&] { return shows("0"); }));
	CHECK(tracks.channel(first) == firstBefore);
	CHECK(tracks.channel(second) == secondBefore);
}

TEST_CASE("the track list keeps quick MIDI output choices while the engine is held", "[ui]")
{
	test::CommandHolds holds;
	auto backend = std::make_unique<midi::DummyBackend>();
	backend->addLoopback("A");
	backend->addLoopback("B");
	std::vector<std::unique_ptr<midi::Backend>> backends;
	backends.push_back(std::move(backend));
	Tracks tracks(std::move(backends));
	const test::ReleaseHolds release{holds};
	auto& app = tracks.app;
	app.engine().registerCommand({"test.hold", 1, "Holds the command thread for the test to release it.",
									 engine::CommandInfo{}.parameters, Json::object(), false},
		[&holds](engine::CommandContext&) { return holds.hold(); });
	engine::Client holder(app.engine(), "holder");
	const uint64_t first = tracks.add({{"type", "midi"}});
	const uint64_t second = tracks.add({{"type", "midi"}});
	tracks.rows(2);
	Json controls = app.call("settings.get", {{"key", "ui.trackControls"}}).at("value");
	controls["midi"] = {"output"};
	app.call("settings.set", {{"key", "ui.trackControls"}, {"value", controls}});
	const std::string output = row(first) + " select[control=output]";
	const std::string other = row(second) + " select[control=output]";
	REQUIRE(app.waitUntil([&] { return test::selectOptions(app, output).size() == 3; }));
	tracks.list.select({first, second});
	ui::EngineBinding& binding = app.appUi().binding();
	REQUIRE(app.waitUntil([&] { return binding.waiting("project.get") == 0; }));
	holder.send("test.hold");
	REQUIRE(holds.waitEntered(1));
	tracks.chooseOutput(output, "dummy/out/A");
	CHECK(test::selectedOption(app, output) == "A");
	tracks.chooseOutput(output, "0");
	CHECK(test::selectedOption(app, output) == "Not Connected");
	// Keyboard routing uses the modifiers of the key, even though Change carries only the chosen value.
	tracks.click(output);
	app.ui().key(std::nullopt, "Shift+Alt+Down");
	tracks.click(output);
	CHECK(test::selectedOption(app, output) == "A");
	CHECK(test::selectedOption(app, other) == "A");
	holds.release(1);
	REQUIRE(app.waitUntil([&] { return tracks.channel(second).at("midiPort") == "dummy/out/A"; }));
	CHECK(tracks.channel(first).at("midiPort") == "dummy/out/A");
	app.call("history.undo");
	REQUIRE(app.waitUntil([&] { return test::selectedOption(app, output) == "Not Connected"; }));
	CHECK(test::selectedOption(app, other) == "Not Connected");
	app.call("history.undo");
	REQUIRE(app.waitUntil([&] { return test::selectedOption(app, output) == "A"; }));
	CHECK(test::selectedOption(app, other) == "Not Connected");
	// A level-only step updates the shared channels without another whole-project read or port query.
	REQUIRE(app.waitUntil([&] { return binding.waiting("project.get") == 0; }));
	const uint64_t answers = tracks.display.answers();
	const Json channel = tracks.channel(first).at("id");
	app.call("channel.set", {{"channel", channel}, {"midiVolume", 90}});
	REQUIRE(app.waitUntil(
		[&]
		{
			for (const Json& current : tracks.display.project().at("channels"))
				if (current.at("id") == channel)
					return current.at("midiVolume") == 90;
			return false;
		}));
	CHECK(tracks.display.answers() == answers);
	CHECK(binding.waiting("project.get") == 0);
	CHECK(binding.waiting("midi.ports") == 0);
}

// #122: the W buttons of a track and of its automation tracks show off, enabled and writing (reference manual p. 871).
TEST_CASE("Write Automation on tracks and automation tracks shows whether it is enabled and writing", "[ui]")
{
	Tracks tracks;
	auto& app = tracks.app;
	const uint64_t audio = tracks.add({{"type", "audio"}});
	tracks.rows(1);
	Json controls = app.call("settings.get", {{"key", "ui.trackControls"}}).at("value");
	controls["audio"] = {"read", "write"};
	app.call("settings.set", {{"key", "ui.trackControls"}, {"value", controls}});
	const std::string write = row(audio) + " button.write";
	const auto has = [&app](const std::string& selector, const char* state)
	{
		const Json found = elements(app, selector);
		return found.size() == 1 && hasClass(found.at(0), state);
	};
	REQUIRE(app.waitUntil([&] { return elements(app, write).size() == 1; }));

	// The track's W is track.set's writeAutomation.
	tracks.click(write);
	REQUIRE(app.waitUntil([&] { return tracks.track(audio).at("writeAutomation") == true; }));
	CHECK(has(write, "checked"));
	CHECK(!has(write, "writing"));
	// Writing while a pass runs on one of the track's lanes: a fader move during playback, which adds the volume lane.
	const auto channel = tracks.channel(audio).at("id");
	app.call("transport.play");
	app.call("channel.set", {{"channel", channel}, {"volume", -6.0}});
	REQUIRE(app.waitUntil([&] { return has(write, "writing"); }));
	CHECK(!has(write, "writing-plugin")); // the inverted color is for plugin parameters only

	// A click while it writes is the punch out (reference manual pp. 872, 885): the track stays write-enabled, and the
	// next fader move starts a new pass.
	tracks.click(write);
	REQUIRE(app.waitUntil([&] { return !has(write, "writing"); }));
	CHECK(has(write, "checked"));
	CHECK(tracks.track(audio).at("writeAutomation") == true);
	app.call("channel.set", {{"channel", channel}, {"volume", -3.0}});
	REQUIRE(app.waitUntil([&] { return has(write, "writing"); }));

	// The automation track's W is its lane's own write; it shows the pass too, and a click on it punches the lane out.
	tracks.click(row(audio) + " .automation-toggle");
	const std::string laneWrite = row(audio) + " .automation-write";
	REQUIRE(app.waitUntil([&] { return has(laneWrite, "writing"); }));
	CHECK(!has(laneWrite, "checked"));
	tracks.click(laneWrite);
	REQUIRE(app.waitUntil([&] { return !has(laneWrite, "writing") && !has(write, "writing"); }));
	CHECK(app.call("automationLane.list", {{"track", audio}}).at("lanes").at(0).at("write") == false);
	// Not writing, a click turns the lane's write on.
	tracks.click(laneWrite);
	REQUIRE(app.waitUntil(
		[&] { return app.call("automationLane.list", {{"track", audio}}).at("lanes").at(0).at("write") == true; }));
	CHECK(has(laneWrite, "checked"));

	// Stopping ends the pass: enabled again.
	app.call("transport.stop");
	REQUIRE(app.waitUntil([&] { return !has(write, "writing") && !has(laneWrite, "writing"); }));
	CHECK(has(write, "checked"));
	CHECK(has(laneWrite, "checked"));
}

// #2461: the automation track turns red while it is written, and its delta indicator shows how far the new value is
// from the previously automated one (reference manual p. 872).
TEST_CASE("an automation track that is written turns red and shows the delta to the previous curve", "[ui]")
{
	Tracks tracks;
	auto& app = tracks.app;
	const uint64_t audio = tracks.add({{"type", "audio"}});
	tracks.rows(1);
	const auto channel = tracks.channel(audio).at("id");
	const Json lane = app.call("automationLane.add", {{"track", audio}, {"target", {{"type", "volume"}}}});
	app.call("automationPoint.add",
		{{"lane", lane.at("lane").at("id")}, {"points", {{{"position", 0}, {"value", -6.0}, {"shape", "step"}}}}});
	app.call("track.set", {{"track", audio}, {"writeAutomation", true}});
	tracks.click(row(audio) + " .automation-toggle");
	const std::string automationRow = row(audio) + " .automation-row";
	const std::string delta = automationRow + " .automation-delta";
	const auto has = [&app](const std::string& selector, const char* state)
	{
		const Json found = elements(app, selector);
		return found.size() == 1 && hasClass(found.at(0), state);
	};
	REQUIRE(app.waitUntil([&] { return elements(app, delta).size() == 1; }));
	CHECK(!has(automationRow, "writing"));
	CHECK(has(delta, "hidden"));

	app.call("transport.play");
	app.call("channel.set", {{"channel", channel}, {"volume", -3.0}});
	REQUIRE(app.waitUntil([&] { return has(automationRow, "writing"); }));
	REQUIRE(app.waitUntil([&] { return !has(delta, "hidden"); }));
	CHECK(elements(app, delta).at(0).value("text", "") == "+3.0 dB");
	REQUIRE(app.waitUntil([&] { return elements(app, ".event-display .automation-lane.writing").size() == 1; }));

	// The deviation follows the value written.
	app.call("channel.set", {{"channel", channel}, {"volume", -9.0}});
	REQUIRE(app.waitUntil([&] { return elements(app, delta).at(0).value("text", "") == "-3.0 dB"; }));

	// Stopped, the track is no longer red, and the indicator is gone.
	app.call("transport.stop");
	REQUIRE(app.waitUntil([&] { return !has(automationRow, "writing") && has(delta, "hidden"); }));
	CHECK(elements(app, ".event-display .automation-lane.writing").empty());
}

// #122: enabling Write Automation turns reading on for the track's existing lanes (reference manual p. 871), in one
// undo step.
TEST_CASE("Write Automation enables reading for the track's existing lanes", "[ui]")
{
	Tracks tracks;
	auto& app = tracks.app;
	const uint64_t audio = tracks.add({{"type", "audio"}});
	tracks.rows(1);
	Json controls = app.call("settings.get", {{"key", "ui.trackControls"}}).at("value");
	controls["audio"] = {"read", "write"};
	app.call("settings.set", {{"key", "ui.trackControls"}, {"value", controls}});
	const Json lane =
		app.call("automationLane.add", {{"track", audio}, {"target", {{"type", "volume"}}}, {"read", false}})
			.at("lane")
			.at("id");
	const std::string write = row(audio) + " button.write";
	const std::string read = row(audio) + " button.read";
	REQUIRE(app.waitUntil(
		[&]
		{
			return elements(app, write).size() == 1 && !hasClass(elements(app, read).at(0), "checked") &&
				!elements(app, read).at(0).at("attributes").contains("disabled");
		}));
	tracks.click(write);
	REQUIRE(app.waitUntil(
		[&]
		{
			return tracks.track(audio).at("writeAutomation") == true &&
				app.call("automationLane.list", {{"track", audio}}).at("lanes").at(0).at("read") == true;
		}));
	REQUIRE(app.waitUntil([&] { return hasClass(elements(app, read).at(0), "checked"); }));
	CHECK(app.call("history.get").at("steps").back().at("action") == "Change track");
	app.call("history.undo");
	REQUIRE(app.waitUntil(
		[&]
		{
			return tracks.track(audio).at("writeAutomation") == false &&
				app.call("automationLane.list", {{"track", audio}}).at("lanes").at(0).at("read") == false;
		}));
	REQUIRE(app.waitUntil([&] { return !hasClass(elements(app, read).at(0), "checked"); }));
	CHECK(lane.get<uint64_t>() != 0);
}

// #122: folders leave Write Automation out of their default controls, since one without a group channel can't write;
// a folder with a group channel can still add W.
TEST_CASE("Write Automation is left out of a folder track's default controls", "[ui]")
{
	Tracks tracks;
	const uint64_t plain = tracks.add({{"type", "folder"}});
	const uint64_t withChannel = tracks.add({{"type", "folder"}, {"groupChannel", true}});
	tracks.rows(2);
	Json controls = tracks.app.call("settings.get", {{"key", "ui.trackControls"}}).at("value");
	CHECK(controls.at("folder") == Json{"mute", "solo", "read", "groupEditing"});
	CHECK(elements(tracks.app, row(plain) + " button.write").empty());
	CHECK(elements(tracks.app, row(withChannel) + " button.write").empty());

	controls["folder"] = {"mute", "solo", "read", "write", "groupEditing"};
	tracks.app.call("settings.set", {{"key", "ui.trackControls"}, {"value", controls}});
	const std::string write = row(withChannel) + " button.write";
	REQUIRE(tracks.app.waitUntil([&] { return elements(tracks.app, write).size() == 1; }));
	CHECK(elements(tracks.app, row(plain) + " button.write").empty());
	tracks.click(write);
	REQUIRE(tracks.app.waitUntil([&] { return tracks.track(withChannel).at("writeAutomation") == true; }));
}

// #122: Trim Automation is opt-in, switches track.set's trimAutomation, and is left out of a track without a
// channel, as Read and Write are.
TEST_CASE("Trim Automation in the track list switches a track's trim mode", "[ui]")
{
	Tracks tracks;
	auto& app = tracks.app;
	const uint64_t audio = tracks.add({{"type", "audio"}});
	const uint64_t plain = tracks.add({{"type", "folder"}});
	const uint64_t withChannel = tracks.add({{"type", "folder"}, {"groupChannel", true}});
	tracks.rows(3);
	Json controls = app.call("settings.get", {{"key", "ui.trackControls"}}).at("value");
	for (const auto& [type, list] : controls.items())
		for (const Json& control : list)
		{
			INFO(type);
			CHECK(control != "trim");
		}
	controls["audio"] = {"trim"};
	controls["folder"] = {"trim"};
	app.call("settings.set", {{"key", "ui.trackControls"}, {"value", controls}});
	const std::string trim = row(audio) + " button.trim";
	const auto disabled = [&app](const std::string& selector)
	{
		const Json found = elements(app, selector);
		return found.size() == 1 && found.at(0).at("attributes").contains("disabled");
	};
	REQUIRE(app.waitUntil([&] { return elements(app, trim).size() == 1; }));
	CHECK(!disabled(trim));
	CHECK(!hasClass(elements(app, trim).at(0), "checked"));
	tracks.click(trim);
	REQUIRE(app.waitUntil([&] { return tracks.track(audio).at("trimAutomation") == true; }));
	REQUIRE(app.waitUntil([&] { return hasClass(elements(app, trim).at(0), "checked"); }));
	app.call("track.set", {{"track", audio}, {"trimAutomation", false}});
	REQUIRE(app.waitUntil([&] { return !hasClass(elements(app, trim).at(0), "checked"); }));

	const std::string plainTrim = row(plain) + " button.trim";
	const std::string groupTrim = row(withChannel) + " button.trim";
	REQUIRE(app.waitUntil([&] { return elements(app, groupTrim).size() == 1; }));
	CHECK(elements(app, plainTrim).empty());
	CHECK(!disabled(groupTrim));
	tracks.click(groupTrim);
	REQUIRE(app.waitUntil([&] { return tracks.track(withChannel).at("trimAutomation") == true; }));
	REQUIRE(app.waitUntil([&] { return hasClass(elements(app, groupTrim).at(0), "checked"); }));
}

// #122: W in the writing color inverted while only plugin parameters are written (reference manual p. 871).
TEST_CASE("Write Automation shows when only plugin parameters are written", "[ui]")
{
	Tracks tracks;
	auto& app = tracks.app;
	const uint64_t audio = tracks.add({{"type", "audio"}});
	tracks.rows(1);
	Json controls = app.call("settings.get", {{"key", "ui.trackControls"}}).at("value");
	controls["audio"] = {"write"};
	app.call("settings.set", {{"key", "ui.trackControls"}, {"value", controls}});
	const std::string write = row(audio) + " button.write";
	const auto has = [&app](const std::string& selector, const char* state)
	{
		const Json found = elements(app, selector);
		return found.size() == 1 && hasClass(found.at(0), state);
	};
	REQUIRE(app.waitUntil([&] { return elements(app, write).size() == 1; }));
	const auto channel = tracks.channel(audio).at("id");
	const Json slot =
		app.call("plugin.insert", {{"channel", channel}, {"plugin", "builtin:gainPan"}}).at("slot").at("id");
	app.call("track.set", {{"track", audio}, {"writeAutomation", true}});
	app.call("transport.play");
	app.call("parameter.set",
		{{"channel", channel}, {"target", {{"type", "plugin"}, {"slot", slot}, {"parameter", 0}}}, {"value", -3.0}});
	REQUIRE(app.waitUntil([&] { return has(write, "writing-plugin"); }));
	CHECK(has(write, "writing"));
	// A channel parameter written too: the plain writing color.
	app.call("channel.set", {{"channel", channel}, {"volume", -6.0}});
	REQUIRE(app.waitUntil([&] { return !has(write, "writing-plugin"); }));
	CHECK(has(write, "writing"));
	app.call("transport.stop");
	REQUIRE(app.waitUntil([&] { return !has(write, "writing"); }));
}

// Reference manual p. 1600: Select Channel/Track on Solo.
TEST_CASE("Select Channel/Track on Solo selects the track on a click on Solo only while the preference is on", "[ui]")
{
	Tracks tracks;
	const uint64_t a = tracks.add({{"type", "audio"}, {"name", "A"}});
	const uint64_t b = tracks.add({{"type", "audio"}, {"name", "B"}});
	tracks.rows(2);
	tracks.click(row(a) + " .track-name");
	REQUIRE(tracks.list.selection() == std::vector<uint64_t>{a});

	// Off by default: a click on Solo leaves the selection as it is, also an exclusive Ctrl-click.
	tracks.click(row(b) + " button.solo");
	REQUIRE(tracks.app.waitUntil([&] { return tracks.channel(b).at("solo") == true; }));
	CHECK(tracks.list.selection() == std::vector<uint64_t>{a});
	tracks.click(row(a) + " button.solo", {"ctrl"});
	CHECK(tracks.list.selection() == std::vector<uint64_t>{a});

	// On from another client: a click on Solo selects the track.
	tracks.app.call("settings.set", {{"key", "ui.selectOnSolo"}, {"value", true}});
	tracks.app.shell().step(std::chrono::milliseconds(0));
	tracks.click(row(b) + " button.solo");
	CHECK(tracks.list.selection() == std::vector<uint64_t>{b});

	// Off again: the selection stays where it is.
	tracks.app.call("settings.set", {{"key", "ui.selectOnSolo"}, {"value", false}});
	tracks.app.shell().step(std::chrono::milliseconds(0));
	tracks.click(row(a) + " button.solo");
	CHECK(tracks.list.selection() == std::vector<uint64_t>{b});
}

TEST_CASE(
	"a new instrument track plays its MIDI input at once, and record enable moves with the selection (#2887)", "[ui]")
{
	auto dummy = std::make_unique<midi::DummyBackend>();
	dummy->addLoopback("Keys");
	midi::DummyBackend& ports = *dummy;
	std::vector<std::unique_ptr<midi::Backend>> backends;
	backends.push_back(std::move(dummy));
	Tracks tracks(std::move(backends));
	auto& app = tracks.app;
	app.call("audio.setDevice", {{"backend", "dummy"}, {"blockSize", 64}, {"captureSeconds", 1}, {"start", false}});
	app.call("midi.ports"); // opens the inputs
	const auto addInstrument = [&]
	{
		const size_t before = tracks.order().size();
		tracks.click("#add-track");
		REQUIRE(app.waitUntil([&] { return !elements(app, "#add-track-dialog").empty(); }));
		tracks.click("#type-instrument");
		tracks.click("#add-track-confirm");
		REQUIRE(app.waitUntil([&] { return tracks.order().size() == before + 1; }));
		uint64_t added = 0;
		const Json project = app.call("project.get");
		for (const Json& track : project.at("tracks"))
			added = std::max(added, track.at("id").get<uint64_t>());
		return added;
	};
	const auto armed = [&](uint64_t track) { return tracks.channel(track).at("recordEnable").get<bool>(); };
	const uint64_t first = addInstrument();
	REQUIRE(app.waitUntil([&] { return armed(first); }));

	// Without any other click the key played on a MIDI port sounds.
	app.call("channel.set", {{"channel", tracks.track(first).at("channel")}, {"instrument", "noteProbe"}});
	app.call("audio.render", {{"frames", 64}});
	app.call("midi.capture", {{"start", true}});
	audio::MidiMessage on;
	on.size = 3;
	on.bytes = {0x90, 60, 100};
	ports.openOutput("Keys")->send(on, hostTime() - 1000000000);
	app.call("audio.render", {{"frames", 128}});
	const Json captured = app.call("midi.capture").at("captured");
	CHECK(std::any_of(captured.begin(), captured.end(),
		[](const Json& each) { return each.at("bytes").at(0) == 0x90 && each.at("bytes").at(1) == 60; }));

	// Another one takes it over, also in its button, and so does a click or an arrow key.
	const uint64_t second = addInstrument();
	REQUIRE(app.waitUntil([&] { return armed(second) && !armed(first); }));
	REQUIRE(app.waitUntil(
		[&]
		{
			return hasClass(elements(app, row(second) + " button.record").at(0), "checked") &&
				!hasClass(elements(app, row(first) + " button.record").at(0), "checked");
		}));
	tracks.click(row(first) + " .track-name");
	REQUIRE(app.waitUntil([&] { return armed(first) && !armed(second); }));
	app.ui().key(std::nullopt, "Down");
	REQUIRE(app.waitUntil([&] { return armed(second) && !armed(first); }));

	// Its button switches it off, and off it stays.
	REQUIRE(app.waitUntil([&] { return hasClass(elements(app, row(second) + " button.record").at(0), "checked"); }));
	tracks.click(row(second) + " button.record");
	REQUIRE(app.waitUntil([&] { return !armed(second); }));
	REQUIRE(app.waitUntil([&] { return !hasClass(elements(app, row(second) + " button.record").at(0), "checked"); }));

	// Without the preference a selection changes nothing.
	app.call("settings.set", {{"key", "editing.recordSelectedMidi"}, {"value", false}});
	tracks.click(row(first) + " .track-name");
	REQUIRE(app.waitUntil([&] { return tracks.list.selection() == std::vector<uint64_t>{first}; }));
	app.shell().step(std::chrono::milliseconds(0)); // sends the selection, before the calls below
	CHECK(!armed(first));
	CHECK(!armed(second));
}

TEST_CASE("M, S, R and W switch the selected tracks (#2889)", "[ui]")
{
	Tracks tracks;
	auto& app = tracks.app;
	app.call("settings.set", {{"key", "editing.recordSelectedMidi"}, {"value", false}});
	const uint64_t audio = tracks.add({{"type", "audio"}});
	const uint64_t instrument = tracks.add({{"type", "instrument"}});
	const uint64_t group = tracks.add({{"type", "group"}});
	const uint64_t folder = tracks.add({{"type", "folder"}});
	const uint64_t marker = tracks.add({{"type", "marker"}});
	tracks.rows(5);
	const auto channelHas = [&](uint64_t track, const char* key) { return tracks.channel(track).at(key).get<bool>(); };
	const auto writes = [&](uint64_t track) { return tracks.track(track).at("writeAutomation").get<bool>(); };
	// The command goes out with the key, before what the test asks the engine next.
	const auto press = [&](const char* key) { app.ui().key(std::nullopt, key); };
	tracks.click(row(audio) + " .track-name");

	// One track: as its buttons.
	press("M");
	CHECK(channelHas(audio, "mute"));
	CHECK(!channelHas(instrument, "mute"));
	REQUIRE(app.waitUntil([&] { return hasClass(elements(app, row(audio) + " button.mute").at(0), "checked"); }));
	press("S");
	CHECK(channelHas(audio, "solo"));
	press("R");
	CHECK(channelHas(audio, "recordEnable"));
	press("W");
	CHECK(writes(audio));
	press("M");
	press("S");
	press("R");
	press("W");
	CHECK(!channelHas(audio, "mute"));
	CHECK(!channelHas(audio, "solo"));
	CHECK(!channelHas(audio, "recordEnable"));
	CHECK(!writes(audio));

	// Several, of which one is on: all on in one undo step, then all off. Tracks without the switch are left out.
	app.call("channel.set", {{"channel", tracks.track(group).at("channel")}, {"mute", true}});
	tracks.list.select({audio, instrument, group, folder, marker});
	const auto steps = app.call("history.get").at("position").get<int>();
	press("M");
	for (const uint64_t track : {audio, instrument, group})
		CHECK(channelHas(track, "mute"));
	CHECK(tracks.track(folder).at("mute") == true);
	CHECK(app.call("history.get").at("position") == steps + 1);
	press("M");
	for (const uint64_t track : {audio, instrument, group})
		CHECK(!channelHas(track, "mute"));
	CHECK(tracks.track(folder).at("mute") == false);
	press("R");
	CHECK(channelHas(audio, "recordEnable"));
	CHECK(channelHas(instrument, "recordEnable"));
	CHECK(!channelHas(group, "recordEnable"));
	press("S");
	CHECK(channelHas(group, "solo"));
	CHECK(tracks.track(folder).at("solo") == true);
	press("W");
	CHECK(writes(instrument));
	CHECK(writes(group));

	// Monitor has no key; it runs by name, as scripts and macros run it.
	REQUIRE(!app.lua().run("gnubase.ui.command{command = 'track.monitorSelected'}", "monitor").has_value());
	REQUIRE(app.waitUntil([&] { return channelHas(audio, "monitor") && channelHas(instrument, "monitor"); }));

	// Typing a name doesn't switch anything.
	tracks.list.select({audio});
	app.ui().key(std::nullopt, "Alt+F2");
	app.ui().text(std::nullopt, "m");
	press("M");
	CHECK(!channelHas(audio, "mute"));
	press("Escape");

	// Without a selection they do nothing.
	tracks.list.select({});
	press("M");
	CHECK(!channelHas(audio, "mute"));
}

// #2726, reference manual p. 221: a folder without a group channel has Mute and Solo of its own.
TEST_CASE("a folder without a group channel has Mute and Solo buttons that mute and solo the tracks inside it", "[ui]")
{
	Tracks tracks;
	auto& app = tracks.app;
	const uint64_t plain = tracks.add({{"type", "folder"}});
	const uint64_t inside = tracks.add({{"type", "audio"}, {"parent", plain}});
	const uint64_t withChannel = tracks.add({{"type", "folder"}, {"groupChannel", true}});
	tracks.rows(3);
	const auto checked = [&app](uint64_t track, const char* control)
	{
		const Json found = elements(app, row(track) + " button." + control);
		return found.size() == 1 && hasClass(found.at(0), "checked");
	};
	for (const char* control : {"mute", "solo"})
	{
		CHECK(elements(app, row(plain) + " button." + control).size() == 1);
		CHECK(elements(app, row(withChannel) + " button." + control).size() == 1);
	}

	tracks.click(row(plain) + " button.mute");
	REQUIRE(app.waitUntil([&] { return tracks.track(plain).at("mute") == true; }));
	REQUIRE(app.waitUntil([&] { return checked(plain, "mute"); }));
	CHECK(tracks.channel(inside).at("mute") == false);
	CHECK(!checked(inside, "mute"));
	tracks.click(row(plain) + " button.mute");
	REQUIRE(app.waitUntil([&] { return tracks.track(plain).at("mute") == false; }));
	REQUIRE(app.waitUntil([&] { return !checked(plain, "mute"); }));

	tracks.click(row(plain) + " button.solo");
	REQUIRE(app.waitUntil([&] { return tracks.track(plain).at("solo") == true; }));
	REQUIRE(app.waitUntil([&] { return checked(plain, "solo"); }));
	CHECK(tracks.channel(inside).at("solo") == false);
	// Another change to the engine shows too.
	app.call("history.undo");
	REQUIRE(app.waitUntil([&] { return !checked(plain, "solo"); }));
	CHECK(tracks.track(plain).at("solo") == false);

	// A folder with a group channel still has its channel's buttons.
	tracks.click(row(withChannel) + " button.mute");
	REQUIRE(app.waitUntil([&] { return tracks.channel(withChannel).at("mute") == true; }));
	CHECK(tracks.track(withChannel).at("mute") == false);
}

namespace
{
	// The track controls settings dialog's open, with the values of a list's rows and what the lists and the preview
	// show.
	struct ControlsDialog
	{
		explicit ControlsDialog(Tracks& tracks) : tracks(tracks)
		{
			tracks.click("#track-controls-settings");
			REQUIRE(tracks.app.waitUntil([&tracks] { return isOpen(tracks.app); }));
		}

		static bool isOpen(test::UiApp& app) { return !elements(app, "#track-controls-dialog").empty(); }

		std::vector<std::string> values(const std::string& list) const
		{
			std::vector<std::string> values;
			for (const Json& item : elements(tracks.app, list + " > listitem"))
				values.push_back(item.at("attributes").at("value").get<std::string>());
			return values;
		}

		// The group numbers the visible list shows, by control.
		std::map<std::string, std::string> numbers() const
		{
			std::map<std::string, std::string> shown;
			for (const Json& item : elements(tracks.app, "#visible-controls > listitem"))
			{
				const std::string control = item.at("attributes").at("value").get<std::string>();
				const Json found = elements(tracks.app, "#visible-controls > [value=" + control + "] .group-number");
				if (!found.empty())
					shown[control] = found.at(0).at("text").get<std::string>();
			}
			return shown;
		}

		std::string value(const std::string& selector) const
		{
			return elements(tracks.app, selector).at(0).at("attributes").value("value", "");
		}

		void type(const std::string& selector, const std::string& text) const
		{
			tracks.click(selector, {}, 2);
			tracks.app.ui().key(std::nullopt, "Mod+A");
			tracks.app.ui().text(std::nullopt, text);
			tracks.app.ui().key(std::nullopt, "Enter");
			tracks.app.shell().step(std::chrono::milliseconds(0));
		}

		// Text in the preset's name field, which Enter would leave with OK.
		void name(const std::string& text) const
		{
			tracks.click("#controls-preset-name");
			tracks.app.ui().key(std::nullopt, "Mod+A");
			tracks.app.ui().text(std::nullopt, text);
		}

		// Opens the presets list, moves the selection down that many options with the arrow keys and closes it.
		void choosePreset(int down) const
		{
			tracks.click("#controls-preset");
			for (int i = 0; i < down; ++i)
				tracks.app.ui().key(std::nullopt, "Down");
			tracks.click("#controls-preset");
		}

		void select(const std::vector<std::string>& controls) const
		{
			for (size_t i = 0; i < controls.size(); ++i)
				tracks.click("#visible-controls > [value=" + controls[i] + "]",
					i == 0 ? std::vector<std::string>{} : std::vector<std::string>{"ctrl"});
		}

		void ok() const
		{
			tracks.click("#controls-ok");
			REQUIRE(tracks.app.waitUntil([&] { return !isOpen(tracks.app); }));
		}

		Tracks& tracks;
	};

	using Strings = std::vector<std::string>;
}

TEST_CASE("the track controls settings dialog groups controls and keeps a group together", "[ui]")
{
	Tracks tracks;
	tracks.add({{"type", "audio"}});
	tracks.rows(1);
	const auto groups = [&tracks]
	{ return tracks.app.call("settings.get", {{"key", "ui.trackControlGroups"}}).at("value"); };
	const ControlsDialog dialog(tracks);
	const Strings all{"mute", "solo", "record", "monitor", "read", "write", "channelConfiguration", "showLanes"};
	CHECK(dialog.values("#visible-controls") == all);
	CHECK(dialog.numbers().empty());

	// Controls that aren't next to each other can't be grouped (reference manual p. 190).
	dialog.select({"solo", "monitor"});
	tracks.click("#controls-group");
	CHECK(dialog.numbers().empty());

	// Group puts the selected controls side by side and numbers the group.
	dialog.select({"record", "monitor"});
	tracks.click("#controls-group");
	CHECK(dialog.numbers() == std::map<std::string, std::string>{{"monitor", "1"}, {"record", "1"}});
	dialog.select({"write", "channelConfiguration"});
	tracks.click("#controls-group");
	CHECK(dialog.numbers().at("write") == "2");
	CHECK(dialog.numbers().at("record") == "1");

	// The preview shows the groups together in a frame as wide as the controls area, with the track list's controls:
	// as wide as they are in a track row.
	CHECK(elements(tracks.app, "#controls-preview button").size() == all.size());
	for (const std::string control : {"mute", "record", "monitor", "channelConfiguration"})
		CHECK(tracks.box("#controls-preview [control=" + control + "]").at("width") ==
			tracks.box("#track-list .track-controls [control=" + control + "]").at("width"));
	CHECK(elements(tracks.app, "#controls-preview .preview-group").size() == 2);
	CHECK(elements(tracks.app, "#controls-preview .preview-group button").size() == 4);
	dialog.type("#controls-area-width", "100");
	const int narrow = tracks.box("#controls-preview").at("width").get<int>();
	dialog.type("#controls-area-width", "200");
	CHECK(tracks.box("#controls-preview").at("width").get<int>() == narrow + 100);

	// A frame wider than the dialog scrolls in the preview's host instead of being cut off.
	dialog.type("#controls-area-width", "700");
	Rml::Context& context = tracks.app.main().context();
	Rml::Element* host = nullptr;
	for (int i = 0; i < context.GetNumDocuments() && host == nullptr; ++i)
		host = context.GetDocument(i)->QuerySelector(".preview-host");
	REQUIRE(host != nullptr);
	CHECK(host->GetScrollWidth() >= static_cast<float>(tracks.box("#controls-preview").at("width").get<int>()));
	CHECK(host->GetScrollWidth() > host->GetClientWidth());
	dialog.type("#controls-area-width", "200");

	// Move Up and Move Down move a group as a whole, and a control past a whole group.
	tracks.click("#visible-controls > [value=monitor]");
	tracks.click("#controls-down");
	CHECK(dialog.values("#visible-controls") ==
		Strings{"mute", "solo", "read", "record", "monitor", "write", "channelConfiguration", "showLanes"});
	tracks.click("#visible-controls > [value=read]");
	tracks.click("#controls-down");
	CHECK(dialog.values("#visible-controls") ==
		Strings{"mute", "solo", "record", "monitor", "read", "write", "channelConfiguration", "showLanes"});

	// A group of fewer than two controls is none: removing one control dissolves it.
	tracks.click("#visible-controls > [value=write]");
	tracks.click("#controls-remove");
	CHECK(dialog.numbers() == std::map<std::string, std::string>{{"monitor", "1"}, {"record", "1"}});

	// Ungroup from the group's first control takes the whole group apart.
	dialog.select({"record"});
	tracks.click("#controls-ungroup");
	CHECK(dialog.numbers().empty());
	// From another member of it, only that control leaves the group.
	dialog.select({"record", "monitor", "read"});
	tracks.click("#controls-group");
	CHECK(dialog.numbers().size() == 3);
	dialog.select({"read"});
	tracks.click("#controls-ungroup");
	CHECK(dialog.numbers() == std::map<std::string, std::string>{{"monitor", "1"}, {"record", "1"}});
	dialog.select({"record", "monitor", "read"});
	tracks.click("#controls-group");
	CHECK(dialog.numbers().size() == 3);
	dialog.select({"monitor"});
	tracks.click("#controls-ungroup");
	CHECK(dialog.numbers().empty()); // record and read are not next to each other any more
	dialog.select({"record", "monitor", "read"});
	tracks.click("#controls-group");
	CHECK(dialog.numbers().size() == 3);
	// OK saves the groups and the dialog shows them again.
	dialog.ok();
	CHECK(groups() == Json({{"audio", Json::array({Json::array({"record", "monitor", "read"})})}}));
	const ControlsDialog again(tracks);
	CHECK(again.numbers().size() == 3);
	// Reset takes the type's groups away.
	tracks.click("#controls-reset");
	CHECK(again.numbers().empty());
	again.ok();
	CHECK(groups() == Json::object());
}

TEST_CASE("the track controls settings dialog resets everything and saves presets", "[ui]")
{
	Tracks tracks;
	tracks.add({{"type", "audio"}});
	tracks.rows(1);
	const auto presets = [&tracks]
	{ return tracks.app.call("settings.get", {{"key", "ui.trackControlPresets"}}).at("value"); };
	const ControlsDialog dialog(tracks);
	const Strings all{"mute", "solo", "record", "monitor", "read", "write", "channelConfiguration", "showLanes"};

	// A preset keeps the controls, groups and widths of all the types, applied or not.
	dialog.select({"monitor"});
	tracks.click("#controls-remove");
	dialog.select({"record", "read"});
	tracks.click("#controls-group");
	dialog.type("#track-name-width", "130");
	dialog.type("#controls-area-width", "60");
	dialog.name("Slim");
	tracks.click("#controls-save-preset");
	const Json slim = presets().at("Slim");
	CHECK(slim.at("controls").at("audio") ==
		Json{"mute", "solo", "record", "read", "write", "channelConfiguration", "showLanes"});
	CHECK(slim.at("groups") == Json({{"audio", Json::array({Json::array({"record", "read"})})}}));
	CHECK(slim.at("widths").at("name") == 130);
	CHECK(slim.at("widths").at("controls").at("audio") == 60);
	CHECK(slim.at("controls").at("tempo") == Json{"tempoTrack", "tempoLock", "currentTempo", "tempoType"});
	CHECK(elements(tracks.app, "#controls-preset").at(0).at("options").at(1).at("selected") == true);

	// Reset All restores the default controls, groups and widths of every type, also the global name width.
	tracks.click("#controls-reset-all");
	CHECK(dialog.values("#visible-controls") == all);
	CHECK(dialog.numbers().empty());
	CHECK(dialog.value("#track-name-width") == "120");
	CHECK(dialog.value("#controls-area-width") == "120");

	// Choosing the preset puts its values into the dialog; OK applies them.
	dialog.choosePreset(1); // after No Preset
	CHECK(dialog.values("#visible-controls") ==
		Strings{"mute", "solo", "record", "read", "write", "channelConfiguration", "showLanes"});
	CHECK(dialog.numbers().size() == 2);
	CHECK(dialog.value("#track-name-width") == "130");
	CHECK(dialog.value("#controls-area-width") == "60");
	CHECK(dialog.value("#controls-preset-name") == "Slim");
	dialog.ok();
	CHECK(tracks.app.call("settings.get", {{"key", "ui.trackControls"}}).at("value").at("audio") ==
		Json{"mute", "solo", "record", "read", "write", "channelConfiguration", "showLanes"});
	CHECK(tracks.app.call("settings.get", {{"key", "ui.trackWidths"}}).at("value").at("name") == 130);

	// Delete takes the chosen preset away.
	const ControlsDialog again(tracks);
	again.choosePreset(1);
	tracks.click("#controls-delete-preset");
	CHECK(presets() == Json::object());
	CHECK(elements(tracks.app, "#controls-preset").at(0).at("options").size() == 1);
	tracks.click("#controls-cancel");
	REQUIRE(tracks.app.waitUntil([&] { return !ControlsDialog::isOpen(tracks.app); }));

	// A preset keeps only the controls its type has (a settings file may hold others, such as trim for audio), and a
	// type without any control saves.
	tracks.app.call("settings.set",
		{{"key", "ui.trackControlPresets"},
			{"value", {{"Odd", {{"controls", {{"audio", Json::array({"mute", "trim", "solo"})}}}}}}}});
	const ControlsDialog odd(tracks);
	odd.choosePreset(1);
	CHECK(odd.values("#visible-controls") == Strings{"mute", "solo"});
	tracks.click("#controls-types > [value=tempo]");
	odd.select({"tempoTrack", "tempoLock", "currentTempo", "tempoType"});
	tracks.click("#controls-remove");
	CHECK(odd.values("#visible-controls").empty());
	odd.name("None");
	tracks.click("#controls-save-preset");
	CHECK(presets().at("None").at("controls").at("tempo") == Json::array());
	odd.ok();
	CHECK(tracks.app.call("settings.get", {{"key", "ui.trackControls"}}).at("value").at("tempo") == Json::array());
}

TEST_CASE("the track controls settings dialog has no untranslated text in pseudo mode", "[ui]")
{
	test::UiApp app({1024, 640}, true);
	app.appUi().showProject();
	app.shell().step(std::chrono::milliseconds(0));
	const Json all = {
		{"audio",
			Json::array({"mute", "solo", "record", "monitor", "read", "write", "timeBase", "channelConfiguration"})},
		{"instrument",
			Json::array({"mute", "solo", "record", "monitor", "read", "write", "timeBase", "program", "editInPlace"})},
		{"midi",
			Json::array({"mute", "solo", "record", "monitor", "read", "write", "timeBase", "midiChannel", "output",
				"program", "editInPlace"})},
		{"group", Json::array({"mute", "solo", "read", "write", "timeBase", "channelConfiguration"})},
		{"effect", Json::array({"mute", "solo", "read", "write", "timeBase", "channelConfiguration"})},
		{"folder", Json::array({"mute", "solo", "read", "write", "groupEditing"})},
		{"tempo", Json::array({"tempoTrack", "tempoLock", "currentTempo", "tempoType"})},
		{"marker",
			Json::array({"addPositionMarker", "addCycleMarker", "activateMarkerTrack", "markerLocate", "markerCycle",
				"markerZoom"})},
		{"ruler", Json::array({"timeFormat", "timeOffsetOn", "timeOffset", "setTimeOffset"})}};
	app.call("settings.set", {{"key", "ui.trackControls"}, {"value", all}});
	app.call("settings.set", {{"key", "ui.trackControlPresets"}, {"value", {{"Mine", Json::object()}}}});
	app.ui().click(std::nullopt, {"#track-controls-settings", 0, std::nullopt}, ui::MouseButton::Left, 1, {});
	REQUIRE(app.waitUntil(
		[&app] { return !app.ui().dom(std::nullopt, "#track-controls-dialog", 0).at("elements").empty(); }));
	app.shell().step(std::chrono::milliseconds(0));
	bool titleChecked = false;
	const Json windows = app.ui().windows().at("windows");
	for (const Json& window : windows)
		for (const Json& document : window.at("documents"))
			if (document.at("visible") == true &&
				std::filesystem::path(document.at("source").get<std::string>()).filename() == "track-controls.rml")
			{
				INFO(document.at("title").get<std::string>());
				CHECK(test::translated(document.at("title").get<std::string>()));
				titleChecked = true;
			}
	CHECK(titleChecked);

	const auto audit = [&app]
	{
		const Json elements = app.ui().dom(std::nullopt, "#track-controls-dialog", 32).at("elements");
		REQUIRE(elements.size() == 1);
		INFO(elements.dump());
		CHECK(test::translatedTree(elements[0]));
	};
	audit();
	for (const char* type : {"audio", "instrument", "midi", "group", "effect", "folder", "tempo", "marker", "ruler"})
	{
		INFO(type);
		app.ui().click(std::nullopt, {std::string("#controls-types > [value=") + type + "]", 0, std::nullopt},
			ui::MouseButton::Left, 1, {});
		app.shell().step(std::chrono::milliseconds(0));
		audit();
	}
	app.ui().click(std::nullopt, {"#controls-cancel", 0, std::nullopt}, ui::MouseButton::Left, 1, {});
	REQUIRE(app.waitUntil(
		[&app] { return app.ui().dom(std::nullopt, "#track-controls-dialog", 0).at("elements").empty(); }));
}

TEST_CASE("the track list's footer has room of its own: the last track scrolls above it", "[ui]")
{
	Tracks tracks;
	uint64_t last = 0;
	for (int i = 0; i < 30; ++i)
		last = tracks.add({{"type", "audio"}});
	tracks.rows(30);
	tracks.display.scrollVertically(1.0e6);
	tracks.app.shell().step(std::chrono::milliseconds(0));
	const Json button = tracks.box("#switch-track-presets");
	const Json controls = tracks.box(row(last) + " .track-controls");
	const Json lastRow = tracks.box(row(last));
	CHECK(controls.at("y").get<int>() + controls.at("height").get<int>() <= button.at("y").get<int>());
	CHECK(lastRow.at("y").get<int>() + lastRow.at("height").get<int>() <=
		tracks.box("#track-list .track-list-footer").at("y").get<int>());
	// The event display's lanes end level with the rows.
	CHECK(tracks.box("event-lanes.events").at("y").get<int>() +
			tracks.box("event-lanes.events").at("height").get<int>() ==
		tracks.box("#track-list .track-rows").at("y").get<int>() +
			tracks.box("#track-list .track-rows").at("height").get<int>());
}

TEST_CASE("the track list keeps a group's controls side by side when the controls area wraps them", "[ui]")
{
	Tracks tracks;
	const uint64_t audio = tracks.add({{"type", "audio"}});
	tracks.rows(1);
	const auto top = [&tracks, audio](const std::string& control)
	{ return tracks.box(row(audio) + " [control=" + control + "]").at("y").get<int>(); };
	// 120 dp hold five of the 24 dp buttons per line: Read ends the first line and Write starts the second.
	CHECK(top("read") == top("monitor"));
	CHECK(top("write") > top("read"));
	CHECK(elements(tracks.app, row(audio) + " .control-group").empty());

	// Read and Write as a group wrap together.
	tracks.app.call("settings.set",
		{{"key", "ui.trackControlGroups"}, {"value", {{"audio", Json::array({Json::array({"read", "write"})})}}}});
	REQUIRE(tracks.app.waitUntil([&] { return !elements(tracks.app, row(audio) + " .control-group").empty(); }));
	CHECK(top("read") == top("write"));
	CHECK(top("read") > top("monitor"));
	CHECK(elements(tracks.app, row(audio) + " .control-group [control]").size() == 2);
	CHECK(elements(tracks.app, row(audio) + " [control]").size() == 8);

	// Members that aren't shown or aren't next to each other leave the rest as it is: no group of one.
	tracks.app.call("settings.set",
		{{"key", "ui.trackControlGroups"},
			{"value", {{"audio", Json::array({Json::array({"read", "trim"}), Json::array({"solo", "write"})})}}}});
	REQUIRE(tracks.app.waitUntil([&] { return elements(tracks.app, row(audio) + " .control-group").empty(); }));
	CHECK(elements(tracks.app, row(audio) + " [control]").size() == 8);
}

TEST_CASE("Switch Presets in the track list recalls a track controls preset and shows its name", "[ui]")
{
	Tracks tracks;
	tracks.add({{"type", "audio"}});
	tracks.rows(1);
	const auto setting = [&tracks](const char* key)
	{ return tracks.app.call("settings.get", {{"key", key}}).at("value"); };
	const auto shown = [&tracks]
	{ return elements(tracks.app, "#track-preset-name").at(0).value("text", std::string()); };
	CHECK(shown().empty());
	// Without presets the menu says so.
	tracks.click("#switch-track-presets");
	CHECK(elements(tracks.app, "#track-presets-menu menuitem[preset]").empty());
	CHECK(elements(tracks.app, "#track-presets-menu menuitem[disabled]").size() == 1);
	tracks.app.ui().key(std::nullopt, "Escape");

	tracks.app.call("settings.set",
		{{"key", "ui.trackControlPresets"},
			{"value",
				{{"Slim",
					 {{"controls", {{"audio", Json::array({"mute", "solo"})}}},
						 {"widths", {{"name", 130}, {"controls", {{"audio", 60}}}}}}},
					{"Wide",
						{{"controls", {{"audio", Json::array({"mute", "solo", "record", "read"})}}},
							{"groups", {{"audio", Json::array({Json::array({"record", "read"})})}}},
							{"widths", {{"name", 100}, {"controls", {{"audio", 200}}}}}}}}}});
	tracks.click("#switch-track-presets");
	REQUIRE(
		tracks.app.waitUntil([&] { return elements(tracks.app, "#track-presets-menu menuitem[preset]").size() == 2; }));
	CHECK(elements(tracks.app, "#track-presets-menu menuitem[preset=Slim]").size() == 1);
	tracks.click("#track-presets-menu menuitem[preset=Slim]");
	REQUIRE(tracks.app.waitUntil([&] { return shown() == "Slim"; }));
	CHECK(setting("ui.trackControls").at("audio") == Json{"mute", "solo"});
	CHECK(setting("ui.trackControlGroups") == Json::object());
	CHECK(setting("ui.trackWidths").at("name") == 130);
	CHECK(setting("ui.trackWidths").at("controls").at("audio") == 60);
	CHECK(tracks.app.waitUntil([&] { return tracks.box(".track-list .track-controls").at("width") == 60; }));

	// The chosen preset's items are checked; another one replaces all three settings.
	tracks.click("#switch-track-presets");
	CHECK(elements(tracks.app, "#track-presets-menu menuitem[preset=Slim][checked]").size() == 1);
	tracks.click("#track-presets-menu menuitem[preset=Wide]");
	REQUIRE(tracks.app.waitUntil([&] { return shown() == "Wide"; }));
	CHECK(setting("ui.trackControlGroups") == Json{{"audio", Json::array({Json::array({"record", "read"})})}});
	CHECK(setting("ui.trackWidths").at("name") == 100);

	// A change the preset doesn't hold, such as one from the settings dialog, leaves the corner empty.
	tracks.app.call("settings.set", {{"key", "ui.trackControlGroups"}, {"value", Json::object()}});
	REQUIRE(tracks.app.waitUntil([&] { return shown().empty(); }));
}

TEST_CASE("the MIDI tracks' Output Group and Channel Width sets the width of the output and channel controls", "[ui]")
{
	Tracks tracks;
	tracks.app.call("settings.set",
		{{"key", "ui.trackControls"}, {"value", {{"midi", Json::array({"mute", "solo", "output", "midiChannel"})}}}});
	const uint64_t midi = tracks.add({{"type", "midi"}});
	tracks.rows(1);
	const auto width = [&tracks, midi](const char* control)
	{ return tracks.box(row(midi) + " [control=" + control + "]").at("width").get<int>(); };
	// A controls area wide enough for the unit and the buttons before it (a unit wider than the area shrinks to it).
	tracks.app.call(
		"settings.set", {{"key", "ui.trackWidths"}, {"value", {{"name", 120}, {"controls", {{"midi", 200}}}}}});
	REQUIRE(tracks.app.waitUntil([&] { return !elements(tracks.app, row(midi) + " .output-group").empty(); }));
	// The default is as wide as the two controls always were: 96 and 44 dp, and 2 dp between them.
	REQUIRE(tracks.app.waitUntil([&] { return width("output") == 96; }));
	CHECK(width("midiChannel") == 44);

	// The width is for both: the channel keeps its width and the output takes the rest.
	tracks.app.call("settings.set",
		{{"key", "ui.trackWidths"}, {"value", {{"name", 120}, {"controls", {{"midi", 200}}}, {"output", 180}}}});
	REQUIRE(tracks.app.waitUntil([&] { return width("output") == 134; }));
	CHECK(width("midiChannel") == 44);

	// The unit of the two has the width, and the output control fills what the channel control leaves of it.
	CHECK(tracks.box(row(midi) + " .output-group").at("width") == 180);
	// Apart, the output control has the width alone and the channel control keeps the width its style sheet gives it.
	tracks.app.call("settings.set",
		{{"key", "ui.trackControls"}, {"value", {{"midi", Json::array({"output", "mute", "midiChannel"})}}}});
	REQUIRE(tracks.app.waitUntil([&] { return elements(tracks.app, row(midi) + " .output-group").empty(); }));
	REQUIRE(tracks.app.waitUntil([&] { return width("output") == 180; }));
	CHECK(width("midiChannel") == 44);
	tracks.app.call("settings.set",
		{{"key", "ui.trackControls"}, {"value", {{"midi", Json::array({"mute", "solo", "output", "midiChannel"})}}}});
	REQUIRE(tracks.app.waitUntil([&] { return width("output") == 134; }));

	// Alone, the output control has all of it.
	tracks.app.call(
		"settings.set", {{"key", "ui.trackControls"}, {"value", {{"midi", Json::array({"mute", "solo", "output"})}}}});
	REQUIRE(tracks.app.waitUntil([&] { return width("output") == 180; }));

	// The settings dialog has the field, global like the track name's, and Reset All sets its default.
	const ControlsDialog dialog(tracks);
	CHECK(dialog.value("#output-width") == "180");
	dialog.type("#output-width", "150");
	tracks.click("#controls-ok");
	REQUIRE(tracks.app.waitUntil([&] { return !ControlsDialog::isOpen(tracks.app); }));
	CHECK(tracks.app.call("settings.get", {{"key", "ui.trackWidths"}}).at("value").at("output") == 150);
	REQUIRE(tracks.app.waitUntil([&] { return width("output") == 150; }));
	const ControlsDialog again(tracks);
	tracks.click("#controls-reset-all");
	CHECK(again.value("#output-width") == "142");
	again.ok();
	CHECK(tracks.app.call("settings.get", {{"key", "ui.trackWidths"}}).at("value").at("output") == 142);
}

TEST_CASE("the track list has no untranslated text in pseudo mode", "[ui]")
{
	test::UiApp app({1200, 900}, true);
	app.call("midiDevice.install", {{"name", "Rack"}});
	const Json controls = {
		{"audio",
			Json::array({"mute", "solo", "record", "monitor", "read", "write", "trim", "timeBase", "lock", "volume",
				"pan", "channelConfiguration", "latencyCompensation", "showLanes"})},
		{"instrument",
			Json::array({"mute", "solo", "record", "monitor", "read", "write", "timeBase", "lock", "volume", "pan",
				"program", "editInstrument", "instrument", "editInPlace", "latencyCompensation", "showLanes"})},
		{"midi",
			Json::array({"mute", "solo", "record", "monitor", "read", "write", "timeBase", "lock", "volume", "pan",
				"midiChannel", "output", "program", "editInPlace", "latencyCompensation", "showLanes"})},
		{"folder", Json::array({"mute", "solo", "read", "write", "timeBase", "lock", "volume", "pan", "groupEditing"})},
		{"tempo",
			Json::array(
				{"tempoTrack", "tempoLock", "currentTempo", "tempoType", "tempoLowerLimit", "tempoUpperLimit"})},
		{"marker",
			Json::array({"addPositionMarker", "addCycleMarker", "activateMarkerTrack", "markerLocate", "markerCycle",
				"markerZoom"})},
		{"ruler", Json::array({"timeFormat", "timeOffsetOn", "timeOffset", "setTimeOffset"})},
		{"chord",
			Json::array(
				{"chordRecord", "chordMute", "chordAudition", "resolveDisplayConflicts", "showScales", "timeBase"})},
		{"transpose", Json::array({"transposeMute", "keepInOctave", "transposeLock", "timeBase"})},
		{"arranger",
			Json::array(
				{"arrangerChain", "arrangerItem", "arrangerRepeat", "arrangerMode", "arrangerEditor", "timeBase"})},
		{"signature", Json::array({"signatureLock", "signatureOptions"})}};
	app.call("settings.set", {{"key", "ui.trackControls"}, {"value", controls}});
	app.appUi().showProject();
	app.setDpRatio(1.0F);
	app.shell().step(std::chrono::milliseconds(0));

	const auto add = [&app](const Json& parameters) { return app.call("track.add", parameters); };
	const Json audioAdded = add({{"type", "audio"}, {"name", "Guitar"}});
	const uint64_t audio = audioAdded.at("track").at("id").get<uint64_t>();
	const uint64_t audioChannel = audioAdded.at("channel").at("id").get<uint64_t>();
	const uint64_t instrument = add({{"type", "instrument"}, {"name", "Keys"}, {"instrument", "testSynth"}})
									.at("track")
									.at("id")
									.get<uint64_t>();
	const Json midiAdded = add({{"type", "midi"}, {"name", "Bass"}});
	const uint64_t midi = midiAdded.at("track").at("id").get<uint64_t>();
	app.call("channel.set", {{"channel", midiAdded.at("channel").at("id")}, {"midiPort", "ghost/out/X"}});
	app.call("channel.set", {{"channel", midiAdded.at("channel").at("id")}, {"device", "Gone"}});
	const Json otherMidi = add({{"type", "midi"}, {"name", "Jack"}});
	const uint64_t secondMidi = otherMidi.at("track").at("id").get<uint64_t>();
	app.call("channel.set", {{"channel", otherMidi.at("channel").at("id")}, {"device", "Rack"}});
	app.call("channel.set", {{"channel", otherMidi.at("channel").at("id")}, {"program", 3}});
	add({{"type", "folder"}, {"name", "Group"}, {"groupChannel", true}});
	add({{"type", "tempo"}});
	const uint64_t marker = add({{"type", "marker"}}).at("track").at("id").get<uint64_t>();
	app.call("marker.add", {{"track", marker}, {"position", 0}, {"name", "Intro"}});
	const uint64_t ruler = add({{"type", "ruler"}}).at("track").at("id").get<uint64_t>();
	const uint64_t signature = add({{"type", "signature"}}).at("track").at("id").get<uint64_t>();
	const uint64_t chord = add({{"type", "chord"}}).at("track").at("id").get<uint64_t>();
	add({{"type", "transpose"}});
	const uint64_t arranger = add({{"type", "arranger"}}).at("track").at("id").get<uint64_t>();
	app.call("arranger.add", {{"position", 0}, {"end", 4 * g_quarter}});
	app.call("arranger.addChain", {{"name", "Short"}});
	app.call("trackVersion.add", {{"tracks", Json::array({audio})}});
	const Json slot =
		app.call("plugin.insert", {{"channel", audioChannel}, {"plugin", "builtin:gainPan"}}).at("slot").at("id");
	app.call(
		"automationLane.add", {{"track", audio}, {"target", {{"type", "plugin"}, {"slot", slot}, {"parameter", 0}}}});
	REQUIRE(app.waitUntil([&] { return elements(app, "#track-list listitem").size() == 12; }));
	app.appUi().trackList()->select({audio});
	app.keys().run("track.toggleAutomationSelected", Json::object(), app.main(), nullptr);
	app.shell().step(std::chrono::milliseconds(0));

	const auto selectOptions = [&app](const std::string& selector)
	{
		const Json found = elements(app, selector);
		return found.empty() ? Json::array() : found.at(0).value("options", Json::array());
	};
	REQUIRE(app.waitUntil(
		[&]
		{
			return !elements(app, row(audio) + " .automation-row").empty() &&
				selectOptions(row(instrument) + " select[control=program]").size() == 3 &&
				selectOptions(row(signature) + " select[control=signatureOptions]").size() == 7 &&
				selectOptions(row(ruler) + " select[control=timeFormat]").size() == 5 &&
				selectOptions(row(marker) + " select[control=markerLocate]").size() == 2 &&
				selectOptions(row(chord) + " select[control=chordAudition]").size() >= 2 &&
				selectOptions(row(arranger) + " select[control=arrangerChain]").size() >= 2 &&
				selectOptions(row(midi) + " select[control=output]").size() >= 4;
		}));
	app.shell().step(std::chrono::milliseconds(0));

	const auto audit = [&app](const std::string& selector)
	{
		const Json found = app.ui().dom(std::nullopt, selector, 32).at("elements");
		REQUIRE(found.size() == 1);
		INFO(selector << ": " << found.dump());
		CHECK(found.at(0).at("visible") == true);
		CHECK(test::translatedTree(found.at(0)));
	};
	audit("#track-list");

	// The options with names beside fixed entries: the names are user data, the fixed entries translated.
	const auto option = [&app](const std::string& selector, const std::string& value) -> Json
	{
		const Json found = elements(app, selector);
		if (found.empty())
			return {};
		for (const Json& each : found.at(0).value("options", Json::array()))
			if (each.at("value") == value)
				return each;
		return {};
	};
	const std::string output = row(midi) + " select[control=output]";
	CHECK(option(output, "0").value("text", std::string()) == ui::pseudoLocalize("Not Connected"));
	CHECK(option(output, "ghost/out/X").value("userData", false));
	CHECK(option(output, "device:Rack").value("userData", false));
	CHECK(option(output, "device:Gone").value("userData", false));
	CHECK(option(output, "device:Rack").value("text", std::string()) ==
		app.appUi().strings().text("trackList.outputDevice", {{"name", "Rack"}}));
	CHECK(option(output, "device:Gone").value("text", std::string()) ==
		app.appUi().strings().text("trackList.outputNotInstalled", {{"name", "Gone"}}));
	CHECK(option(output, "ghost/out/X").value("text", std::string()) ==
		app.appUi().strings().text("trackList.outputUnavailable", {{"name", "ghost/out/X"}}));
	CHECK(test::selectedOption(app, row(instrument) + " select[control=program]") == ui::pseudoLocalize("No Program"));
	CHECK(test::selectedOption(app, row(secondMidi) + " select[control=program]") ==
		app.appUi().strings().text("midiDevices.program", {{"program", "4"}}));
	CHECK(test::selectedOption(app, row(signature) + " select[control=signatureOptions]") ==
		ui::pseudoLocalize("Options"));

	// The Switch Presets menu without and with a user preset.
	const auto click = [&app](const std::string& selector)
	{
		app.ui().click(std::nullopt, {selector, 0, std::nullopt}, ui::MouseButton::Left, 1, {});
		app.shell().step(std::chrono::milliseconds(0));
	};
	click("#switch-track-presets");
	REQUIRE(app.waitUntil([&] { return !elements(app, "#track-presets-menu menuitem[disabled]").empty(); }));
	audit("#track-presets-menu");
	CHECK(elements(app, "#track-presets-menu menuitem[disabled]").at(0).value("text", std::string()) ==
		ui::pseudoLocalize("No Presets"));
	app.ui().key(std::nullopt, "Escape");
	app.shell().step(std::chrono::milliseconds(0));
	app.call("settings.set", {{"key", "ui.trackControlPresets"}, {"value", {{"Mine", Json::object()}}}});
	app.shell().step(std::chrono::milliseconds(0));
	click("#switch-track-presets");
	REQUIRE(app.waitUntil([&] { return !elements(app, "#track-presets-menu menuitem[preset=Mine]").empty(); }));
	audit("#track-presets-menu");
	CHECK(elements(app, "#track-presets-menu menuitem[preset=Mine]").at(0).at("attributes").contains("data-i18n-user"));
	app.ui().key(std::nullopt, "Escape");
	app.shell().step(std::chrono::milliseconds(0));

	// The automation parameter selector, with its user parameter name and the plugin's group in its own span.
	click(row(audio) + " .automation-parameter");
	REQUIRE(app.waitUntil(
		[&]
		{
			const Json found = elements(app, "#automation-parameter-menu");
			return !found.empty() && found.at(0).at("visible").get<bool>();
		}));
	audit("#automation-parameter-menu");
	const Json search = elements(app, "#automation-parameter-menu .automation-search");
	REQUIRE(search.size() == 1);
	CHECK(search.at(0).at("attributes").value("placeholder", std::string()) == ui::pseudoLocalize("Search"));
	CHECK(!elements(app, "#automation-parameter-menu menuitem[automation-function=onlyPlugin]").empty());
	app.ui().key(std::nullopt, "Escape");
	app.shell().step(std::chrono::milliseconds(0));

	// The undo steps the track list names itself.
	const auto lastAction = [&app]
	{
		const Json history = app.call("history.get");
		return history.at("steps").at(history.at("position").get<size_t>() - 1).at("action").get<std::string>();
	};
	for (const auto& [action, text] :
		{std::pair{"track.muteSelected", "Mute Tracks"}, std::pair{"track.soloSelected", "Solo Tracks"},
			std::pair{"track.recordEnableSelected", "Record Enable Tracks"},
			std::pair{"track.monitorSelected", "Monitor Tracks"},
			std::pair{"track.writeSelected", "Write Automation of Tracks"}})
	{
		INFO(action);
		const int64_t before = app.call("history.get").at("position").get<int64_t>();
		app.keys().run(action, Json::object(), app.main(), nullptr);
		REQUIRE(app.waitUntil([&] { return app.call("history.get").at("position").get<int64_t>() == before + 1; }));
		CHECK(lastAction() == ui::pseudoLocalize(text));
	}
}

TEST_CASE("track pictures show in the track list, and the Track Pictures Browser sets, imports and resets them", "[ui]")
{
	Tracks tracks;
	const uint64_t audio = tracks.add({{"type", "audio"}, {"name", "Guitar"}});
	tracks.rows(1);
	CHECK(tracks.app.call("settings.get", {{"key", "ui.showTrackPictures"}}).at("value") == false);
	const std::string pictureButton = row(audio) + " .track-picture";
	CHECK(elements(tracks.app, pictureButton).size() == 1);
	CHECK(elements(tracks.app, pictureButton).at(0).at("visible") == false);

	// Show Track Pictures in the track list's context menu shows the squares, checked while they show.
	tracks.rightClick(audio);
	tracks.menuOpen();
	CHECK(elements(tracks.app, menuItem("track.showTrackPictures")).size() == 1);
	CHECK(!elements(tracks.app, menuItem("track.showTrackPictures")).at(0).at("attributes").contains("checked"));
	tracks.choose("track.showTrackPictures");
	REQUIRE(tracks.app.waitUntil(
		[&] { return tracks.app.call("settings.get", {{"key", "ui.showTrackPictures"}}).at("value") == true; }));
	REQUIRE(tracks.app.waitUntil([&] { return elements(tracks.app, pictureButton).at(0).at("visible") == true; }));
	CHECK(hasClass(elements(tracks.app, "#track-list").at(0), "pictures-shown"));

	// A track needs at least two rows for its picture (reference manual p. 194).
	tracks.app.call("trackLayout.set", {{"heights", Json::array({Json{{"track", audio}, {"height", 20}}})}});
	REQUIRE(tracks.app.waitUntil([&] { return elements(tracks.app, pictureButton).at(0).at("visible") == false; }));
	tracks.app.call("trackLayout.set", {{"heights", Json::array({Json{{"track", audio}, {"height", 80}}})}});
	REQUIRE(tracks.app.waitUntil([&] { return elements(tracks.app, pictureButton).at(0).at("visible") == true; }));

	// A double click on the square opens the Track Pictures Browser in the project window.
	tracks.click(pictureButton, {}, 2);
	REQUIRE(tracks.app.waitUntil([&] { return !elements(tracks.app, "#track-pictures-dialog").empty(); }));
	const auto user = [&] { return elements(tracks.app, "#picture-user-list listitem").size(); };
	CHECK(elements(tracks.app, "#picture-factory-list listitem").size() >= 1);
	CHECK(user() == 0);
	CHECK(!elements(tracks.app, "#picture-preview-pane").at(0).at("visible").get<bool>());

	// Import puts a picture into the user library and selects it.
	const test::TempDir dir;
	ui::Image image;
	image.width = 8;
	image.height = 8;
	image.pixels.assign(size_t{8} * 8 * 4, 200);
	REQUIRE(ui::writePng(image, dir.path() / "guitar.png"));
	tracks.click("#picture-import");
	REQUIRE(tracks.app.waitUntil([&] { return tracks.app.shell().fileDialogs().size() == 1; }));
	const auto [dialogId, fileDialog] = *tracks.app.shell().fileDialogs().begin();
	CHECK(fileDialog.many);
	REQUIRE(tracks.app.shell().answerFileDialog(dialogId, {dir.path() / "guitar.png"}));
	REQUIRE(tracks.app.waitUntil([&] { return user() == 1; }));
	const std::string imported = tracks.app.call("track.pictures").at("user").at(0).at("file").get<std::string>();
	CHECK(std::filesystem::is_regular_file(std::filesystem::u8path(imported)));
	CHECK(elements(tracks.app, "#picture-user-list listitem").at(0).at("attributes").at("value") == imported);

	// Preview shows the picture; Rotate, Zoom and Intensity change what OK sends.
	tracks.click("#picture-preview-toggle");
	REQUIRE(tracks.app.waitUntil(
		[&] { return elements(tracks.app, "#picture-preview-pane").at(0).at("visible") == true; }));
	REQUIRE(tracks.app.waitUntil([&] { return !elements(tracks.app, "#picture-preview img").empty(); }));
	tracks.click("#picture-rotate");
	const auto setField = [&tracks](const std::string& selector, const std::string& text)
	{
		tracks.click(selector, {}, 2);
		tracks.app.ui().key(std::nullopt, "Mod+A");
		tracks.app.ui().text(std::nullopt, text);
		tracks.app.ui().key(std::nullopt, "Enter");
		tracks.app.shell().step(std::chrono::milliseconds(0));
	};
	setField("#picture-zoom", "2.5");
	setField("#picture-intensity", "40");
	tracks.click("#picture-ok");
	REQUIRE(tracks.app.waitUntil([&] { return elements(tracks.app, "#track-pictures-dialog").empty(); }));
	const Json track = tracks.track(audio);
	CHECK(track.at("picture") == imported);
	CHECK(track.at("pictureSettings").at("rotation") == 90);
	CHECK(track.at("pictureSettings").at("zoom").get<double>() == Approx(2.5));
	CHECK(track.at("pictureSettings").at("intensity") == 40);
	REQUIRE(tracks.app.waitUntil([&] { return !elements(tracks.app, pictureButton + " img").empty(); }));
	CHECK(elements(tracks.app, pictureButton + " img").at(0).at("attributes").at("src") == imported);

	// The User tab removes the selected picture from the user library; Reset Current Picture clears the track's.
	tracks.click(pictureButton, {}, 2);
	REQUIRE(tracks.app.waitUntil([&] { return !elements(tracks.app, "#track-pictures-dialog").empty(); }));
	tracks.click("#picture-user-tab");
	REQUIRE(
		tracks.app.waitUntil([&] { return elements(tracks.app, "#picture-user-list").at(0).at("visible") == true; }));
	tracks.click("#picture-user-list listitem");
	REQUIRE(tracks.app.waitUntil(
		[&] { return hasClass(elements(tracks.app, "#picture-user-list listitem").at(0), "selected"); }));
	tracks.click("#picture-remove");
	REQUIRE(tracks.app.waitUntil([&] { return user() == 0; }));
	CHECK(!std::filesystem::exists(std::filesystem::u8path(imported)));
	tracks.click("#picture-reset");
	REQUIRE(tracks.app.waitUntil([&] { return tracks.track(audio).at("picture").get<std::string>().empty(); }));
	CHECK(tracks.track(audio).at("pictureSettings") ==
		Json{{"rotation", 0}, {"zoom", 1.0}, {"offsetX", 0.0}, {"offsetY", 0.0}, {"intensity", 0}});
	tracks.click("#track-pictures-dialog button[result=cancel]");
	REQUIRE(tracks.app.waitUntil([&] { return elements(tracks.app, "#track-pictures-dialog").empty(); }));
	REQUIRE(tracks.app.waitUntil([&] { return elements(tracks.app, pictureButton + " img").empty(); }));

	// Show Track Pictures off hides the squares again.
	tracks.rightClick(audio);
	tracks.menuOpen();
	CHECK(elements(tracks.app, menuItem("track.showTrackPictures")).at(0).at("attributes").contains("checked"));
	tracks.choose("track.showTrackPictures");
	REQUIRE(tracks.app.waitUntil([&] { return elements(tracks.app, pictureButton).at(0).at("visible") == false; }));
}

TEST_CASE("the Track Pictures Browser has no untranslated text in pseudo mode", "[ui]")
{
	test::UiApp app({1024, 700}, true);
	app.appUi().showProject();
	const uint64_t track = app.call("track.add", {{"type", "audio"}}).at("track").at("id").get<uint64_t>();
	app.call("settings.set", {{"key", "ui.showTrackPictures"}, {"value", true}});
	REQUIRE(app.waitUntil(
		[&]
		{
			const Json pictures = elements(app, row(track) + " .track-picture");
			return !pictures.empty() && pictures.at(0).at("visible") == true;
		}));
	app.shell().step(std::chrono::milliseconds(0));
	app.ui().click(std::nullopt, {row(track) + " .track-picture", 0, std::nullopt}, ui::MouseButton::Left, 2, {});
	REQUIRE(app.waitUntil([&] { return !elements(app, "#track-pictures-dialog").empty(); }));
	app.shell().step(std::chrono::milliseconds(0));
	const auto audit = [&app](const std::string& selector)
	{
		const Json found = app.ui().dom(std::nullopt, selector, 32).at("elements");
		REQUIRE(found.size() == 1);
		INFO(selector << ": " << found.dump());
		CHECK(test::translatedTree(found.at(0)));
	};
	audit("#track-pictures-dialog");
	app.ui().click(std::nullopt, {"#picture-preview-toggle", 0, std::nullopt}, ui::MouseButton::Left, 1, {});
	app.shell().step(std::chrono::milliseconds(0));
	audit("#track-pictures-dialog");
	app.ui().click(
		std::nullopt, {"#track-pictures-dialog button[result=cancel]", 0, std::nullopt}, ui::MouseButton::Left, 1, {});
	REQUIRE(app.waitUntil([&] { return elements(app, "#track-pictures-dialog").empty(); }));
}
