// SPDX-License-Identifier: GPL-3.0-or-later
// What the track selection follows: the channels selected in the mixers and the other way round (#2923), the tracks
// the user adds, and the events selected (#2920). docs/features/track-list.md and mixer-window.md describe both.
#include "testutils/commandholds.h"
#include "testutils/testutils.h"
#include "uiapp.h"

#include "engine/engine.h"
#include "engine/time/tempomap.h"
#include "ui/automation.h"
#include "ui/docking.h"
#include "ui/enginebinding.h"
#include "ui/eventdisplay.h"
#include "ui/keycommands.h"
#include "ui/mixer.h"
#include "ui/tracklist.h"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

using namespace gnubase;
using engine::Json;

namespace
{
	using Window = std::optional<ui::WindowId>;
	using Ids = std::vector<uint64_t>;

	struct Added
	{
		uint64_t track = 0;
		uint64_t channel = 0;
	};

	struct Project
	{
		Project() : app({1200, 700}), display(app.appUi().showProject()), list(*app.appUi().trackList())
		{
			app.setDpRatio(1.0F);
			app.appUi().docking().open("inspector");
			app.shell().step(std::chrono::milliseconds(0));
		}

		Added add(const std::string& type, const std::string& name)
		{
			const Json added = app.call("track.add", {{"type", type}, {"name", name}});
			return {added.at("track").at("id").get<uint64_t>(),
				added.contains("channel") && added.at("channel").is_object()
					? added.at("channel").at("id").get<uint64_t>()
					: 0};
		}

		Json elements(const std::string& selector, Window window = std::nullopt)
		{
			return app.ui().dom(window, selector, 0).at("elements");
		}

		void click(const std::string& selector, Window window = std::nullopt,
			const std::vector<std::string>& modifiers = {}, int count = 1)
		{
			app.ui().click(window, {selector, 0, std::nullopt}, ui::MouseButton::Left, count, modifiers);
			app.shell().step(std::chrono::milliseconds(0));
		}

		// Waits until the list shows that many rows.
		void rows(size_t count)
		{
			REQUIRE(app.waitUntil([&] { return elements("#track-list listitem").size() == count; }));
			app.shell().step(std::chrono::milliseconds(0));
		}

		Ids selection() const { return list.selection(); }

		void select(const Ids& tracks)
		{
			list.select(tracks);
			app.shell().step(std::chrono::milliseconds(0));
		}

		// Steps until the binding has every answer, so that what the UI does about a change is done.
		void settle()
		{
			app.shell().step(std::chrono::milliseconds(0));
			REQUIRE(app.waitUntil([&] { return app.appUi().binding().waiting() == 0; }));
			app.shell().step(std::chrono::milliseconds(0));
		}

		Ids channels(Window window, const std::string& within)
		{
			Ids ids;
			for (const Json& strip : elements(within + " .mixer-channel.selected", window))
				ids.push_back(std::stoull(strip.at("attributes").at("channel").get<std::string>()));
			return ids;
		}

		uint64_t bus(const std::string& direction)
		{
			const Json project = app.call("project.get");
			for (const Json& each : project.at("busses"))
				if (each.at("direction") == direction)
					return each.at("id").get<uint64_t>();
			FAIL("no " << direction << " bus");
			return 0;
		}

		std::string inspected()
		{
			return elements(".inspector textdisplay.inspector-name").at(0).at("attributes").value("value", "");
		}

		// Whether the track's row is in view, above the list's footer.
		bool inView(uint64_t track)
		{
			const Json row = elements("#track-list listitem[value=\"" + std::to_string(track) + "\"]").at(0).at("box");
			const Json view = elements("#track-list .track-rows").at(0).at("box");
			return row.at("y") >= view.at("y") &&
				row.at("y").get<int>() + row.at("height").get<int>() <=
				view.at("y").get<int>() + view.at("height").get<int>();
		}

		test::UiApp app;
		ui::EventDisplay& display;
		ui::TrackList& list;
	};

	std::string row(uint64_t track)
	{
		return "#track-list listitem[value=\"" + std::to_string(track) + "\"] .track-name";
	}

	std::string name(uint64_t channel)
	{
		return ".mixer-channel[channel=" + std::to_string(channel) + "] .mixer-channel-name";
	}
}

TEST_CASE("the track selection and the channel selection of the mixers follow each other", "[ui]")
{
	Project project;
	auto& app = project.app;
	const Added a = project.add("audio", "A");
	const Added b = project.add("audio", "B");
	const Added marker = project.add("marker", "M");
	const Added c = project.add("audio", "C");
	project.rows(4);
	app.appUi().docking().open("mixer");
	// A mixer that opens shows the tracks selected then.
	project.click(row(b.track));
	app.keys().run("window.mixer", Json::object(), app.main(), nullptr);
	REQUIRE(app.waitUntil([&] { return app.appUi().mixer(1) != nullptr; }));
	const Window window = app.appUi().mixerWindow(1);
	const auto lower = [&] { return project.channels(std::nullopt, "#lower-zone"); };
	const auto upper = [&] { return project.channels(window, ""); };
	REQUIRE(app.waitUntil([&] { return lower() == Ids{b.channel} && upper() == Ids{b.channel}; }));

	// From the track list: one and several tracks, one of them without a channel.
	project.click(row(a.track));
	CHECK(lower() == Ids{a.channel});
	CHECK(upper() == Ids{a.channel});
	project.click(row(b.track), std::nullopt, {"ctrl"});
	CHECK(lower() == Ids{a.channel, b.channel});
	project.select({a.track, marker.track, c.track});
	CHECK(lower() == Ids{a.channel, c.channel});
	CHECK(upper() == Ids{a.channel, c.channel});
	// A track without a channel alone leaves the mixers as they are.
	project.select({marker.track});
	CHECK(lower() == Ids{a.channel, c.channel});

	// From each mixer, to the other one too, without reading the project again. Activate Version lists the versions of
	// the track selected then.
	app.call("trackVersion.add", {{"tracks", {b.track}}});
	const auto versions = [&] { return project.elements("#track-versions-list menuitem[version]").size(); };
	project.click(row(b.track));
	REQUIRE(app.waitUntil([&] { return versions() == 2; }));
	project.click(row(a.track));
	REQUIRE(versions() == 1);
	project.settle();
	size_t reads = 0;
	const ui::Subscription counted =
		app.appUi().binding().onResult("project.get", [&reads](const engine::Result&) { ++reads; });
	project.click(name(b.channel), window);
	CHECK(project.selection() == Ids{b.track});
	CHECK(lower() == Ids{b.channel});
	CHECK(versions() == 2);
	REQUIRE(app.waitUntil([&] { return project.inspected() == "B"; }));
	project.click(name(c.channel), window, {"shift"});
	CHECK(project.selection() == Ids{b.track, c.track});
	CHECK(lower() == Ids{b.channel, c.channel});
	project.click("#lower-zone " + name(a.channel));
	CHECK(project.selection() == Ids{a.track});
	CHECK(upper() == Ids{a.channel});
	project.settle();
	CHECK(reads == 0);

	// A bus has no track: alone it leaves the track selection, and the other mixer, as they are.
	const uint64_t output = project.bus("output");
	project.click(name(output), window);
	CHECK(upper() == Ids{output});
	CHECK(project.selection() == Ids{a.track});
	CHECK(lower() == Ids{a.channel});
	// A click on the selected track, or on its strip in the other mixer, brings the mixers back to it.
	project.click(row(a.track));
	CHECK(project.selection() == Ids{a.track});
	CHECK(upper() == Ids{a.channel});
	CHECK(lower() == Ids{a.channel});
	project.click("#lower-zone " + name(output));
	REQUIRE(lower() == Ids{output});
	project.click(name(a.channel), window);
	CHECK(lower() == Ids{a.channel});
	// A bus's row in the track list, alone, leaves the mixers as they are, also when the row goes.
	app.call("bus.set", {{"bus", output}, {"writeAutomation", true}});
	project.rows(5);
	project.click(row(output));
	REQUIRE(project.list.selectedRows() == Ids{output});
	CHECK(upper() == Ids{a.channel});
	CHECK(lower() == Ids{a.channel});
	app.call("bus.set", {{"bus", output}, {"writeAutomation", false}});
	project.rows(4);
	CHECK(upper() == Ids{a.channel});
	CHECK(lower() == Ids{a.channel});
	project.click(name(output), window);
	project.click(name(b.channel), window, {"ctrl"});
	CHECK(upper() == Ids{b.channel, output});
	CHECK(project.selection() == Ids{b.track});

	// What a side hides is skipped there; when it hides everything selected, its selection stays.
	app.call("mixer.set", {{"mixer", "window1"}, {"hidden", {a.channel}}});
	REQUIRE(app.waitUntil([&] { return project.elements(name(a.channel), window).empty(); }));
	project.select({a.track});
	CHECK(lower() == Ids{a.channel});
	CHECK(upper() == Ids{b.channel, output});
	project.select({a.track, c.track});
	CHECK(lower() == Ids{a.channel, c.channel});
	CHECK(upper() == Ids{c.channel});
	app.call("trackVisibility.set", {{"hidden", {b.track}}});
	REQUIRE(app.waitUntil([&] { return !project.list.shows(b.track); }));
	project.click(name(b.channel), window);
	CHECK(project.selection() == Ids{a.track, c.track});
	CHECK(lower() == Ids{a.channel, c.channel});
	project.click(name(c.channel), window, {"ctrl"});
	CHECK(project.selection() == Ids{c.track});
	CHECK(lower() == Ids{c.channel});

	// Off, the two are independent; on again, the mixers take the track selection.
	app.call("settings.set", {{"key", "ui.syncSelection"}, {"value", false}});
	project.settle();
	project.select({a.track});
	CHECK(lower() == Ids{c.channel});
	project.click(name(c.channel), window);
	CHECK(project.selection() == Ids{a.track});
	app.call("settings.set", {{"key", "ui.syncSelection"}, {"value", true}});
	REQUIRE(app.waitUntil([&] { return lower() == Ids{a.channel}; }));
}

TEST_CASE("selecting a track brings its strip into view with Scroll to Selected Channel, and an added track's strip is "
		  "selected",
	"[ui]")
{
	Project project;
	auto& app = project.app;
	std::vector<Added> tracks;
	tracks.reserve(24);
	for (int i = 0; i < 24; ++i)
		tracks.push_back(project.add("audio", "Track " + std::to_string(i + 1)));
	project.rows(tracks.size());
	app.keys().run("window.mixer", Json::object(), app.main(), nullptr);
	REQUIRE(app.waitUntil([&] { return app.appUi().mixer(1) != nullptr; }));
	const Window window = app.appUi().mixerWindow(1);
	REQUIRE(app.waitUntil([&] { return !project.elements(name(tracks.back().channel), window).empty(); }));
	const auto inView = [&](uint64_t channel)
	{
		const Json strip =
			project.elements(".mixer-channel[channel=" + std::to_string(channel) + "]", window).at(0).at("box");
		const Json view = project.elements(".mixer-channels", window).at(0).at("box");
		return strip.at("x") >= view.at("x") &&
			strip.at("x").get<int>() + strip.at("width").get<int>() <=
			view.at("x").get<int>() + view.at("width").get<int>();
	};
	REQUIRE(!inView(tracks.back().channel));
	project.select({tracks.back().track});
	REQUIRE(project.channels(window, "") == Ids{tracks.back().channel});
	CHECK(!inView(tracks.back().channel)); // off by default
	app.call("settings.set", {{"key", "mixer.scrollToSelectedChannel"}, {"value", true}});
	project.settle();
	project.select({tracks[1].track});
	project.select({tracks.back().track});
	CHECK(inView(tracks.back().channel));

	// The add track dialog adds a track and selects it; the mixer has its channel only with a later read.
	app.keys().run("project.addTrack", Json::object(), app.main(), nullptr);
	REQUIRE(app.waitUntil([&] { return !project.elements("#add-track-confirm").empty(); }));
	project.click("#add-track-confirm");
	project.rows(tracks.size() + 1);
	const Json channel = app.call("project.get").at("tracks").back().at("channel");
	REQUIRE(app.waitUntil([&] { return project.channels(window, "") == Ids{channel.get<uint64_t>()}; }));
	CHECK(inView(channel.get<uint64_t>()));
}

TEST_CASE("tracks that the user adds are selected and scrolled into view, others are not", "[ui]")
{
	const test::TempDir dir;
	Project project;
	auto& app = project.app;
	std::vector<Added> tracks;
	tracks.reserve(20);
	for (int i = 0; i < 20; ++i)
		tracks.push_back(project.add("audio", "Track " + std::to_string(i + 1)));
	project.rows(tracks.size());
	const auto newest = [&](size_t count)
	{
		const Json all = app.call("project.get").at("tracks");
		Ids ids;
		for (size_t i = all.size() - count; i < all.size(); ++i)
			ids.push_back(all[i].at("id").get<uint64_t>());
		return ids;
	};
	// Tracks that another client adds leave the selection alone.
	project.list.select({tracks[0].track});
	const Added other = project.add("audio", "Other");
	project.rows(21);
	project.settle();
	CHECK(project.selection() == Ids{tracks[0].track});
	app.call("track.remove", {{"track", other.track}});
	project.rows(20);
	project.select({tracks.back().track});
	project.display.scrollVertically(0.0);
	REQUIRE(!project.inView(tracks.back().track));

	// The dialog: two tracks below the selected one.
	app.keys().run("project.addTrack", Json::object(), app.main(), nullptr);
	REQUIRE(app.waitUntil([&] { return !project.elements("#track-count").empty(); }));
	project.click("#track-count", std::nullopt, {}, 2);
	app.ui().key(std::nullopt, "Mod+A");
	app.ui().text(std::nullopt, "2");
	app.ui().key(std::nullopt, "Enter");
	project.click("#track-name");
	app.ui().text(std::nullopt, "Vox");
	project.click("#add-track-confirm");
	project.rows(22);
	const Ids two = newest(2);
	REQUIRE(app.waitUntil([&] { return project.selection() == two; }));
	REQUIRE(app.waitUntil([&] { return project.inspected().rfind("Vox", 0) == 0; }));
	CHECK(project.inView(two[0]));
	CHECK(project.inView(two[1]));

	// Undo takes them away; redo brings them back without selecting them.
	project.list.select({tracks[1].track});
	app.call("history.undo");
	project.rows(20);
	app.call("history.redo");
	project.rows(22);
	project.settle();
	CHECK(project.selection() == Ids{tracks[1].track});

	// A double click below the tracks: the lanes' empty area adds a MIDI track without a selection.
	project.list.select({});
	project.display.scrollVertically(1.0e6);
	app.shell().step(std::chrono::milliseconds(0));
	const Json lanes = project.elements("event-lanes.events").at(0).at("box");
	const auto below = [&]
	{ return ui::Point{lanes.at("x").get<int>() + 100, lanes.at("y").get<int>() + lanes.at("height").get<int>() - 6}; };
	// Fewer tracks, so that there is an empty area.
	for (size_t i = 2; i < tracks.size(); ++i)
		app.call("track.remove", {{"track", tracks[i].track}});
	project.rows(4);
	app.ui().click(std::nullopt, {"", 0, below()}, ui::MouseButton::Left, 2, {});
	project.rows(5);
	REQUIRE(app.waitUntil([&] { return project.selection() == newest(1); }));
	const Json midi = app.call("project.get").at("tracks").back();
	CHECK(midi.at("type") == "midi");
	REQUIRE(app.waitUntil([&] { return project.inspected() == midi.at("name"); }));
	CHECK(project.inView(midi.at("id").get<uint64_t>()));

	// Files dropped below the tracks: each audio file's new track.
	std::vector<std::filesystem::path> files;
	for (const char* file : {"one.wav", "two.wav"})
	{
		files.push_back(dir.path() / file);
		test::writeWav(files.back(), {std::vector<float>(4800, 0.25F), 1, 48000});
	}
	app.call("settings.set", {{"key", "editing.onImportAudio"}, {"value", "useSettings"}});
	app.ui().drop(std::nullopt, {"", 0, below()}, files);
	project.rows(7);
	const Ids dropped = newest(2);
	REQUIRE(app.waitUntil([&] { return project.selection() == dropped; }));
	REQUIRE(app.waitUntil([&] { return project.inspected() == "one"; }));
	CHECK(project.inView(dropped[0]));
	CHECK(project.inView(dropped[1]));

	// A track inside a folded folder opens the folder.
	const Added folder = project.add("folder", "Folder");
	project.rows(8);
	const Added inside = project.add("audio", "Inside");
	project.rows(9);
	app.call("track.move", {{"track", inside.track}, {"parent", folder.track}, {"index", 0}});
	project.settle(); // the list has as many rows as before
	project.list.setFolded(folder.track, true);
	// Until the list knows that the track is inside, and has the engine's answer, which would fold the folder again.
	REQUIRE(app.waitUntil(
		[&]
		{
			const std::vector<uint64_t>& lanes = project.display.laneTracks();
			return std::find(lanes.begin(), lanes.end(), inside.track) == lanes.end();
		}));
	project.settle();
	project.list.selectAdded({inside.track});
	app.shell().step(std::chrono::milliseconds(0));
	CHECK(!project.list.folded(folder.track));
	CHECK(project.selection() == Ids{inside.track});
}

// The engine's answers to the list's earlier changes don't undo its later ones (#3191).
TEST_CASE("a folder folded and unfolded before the engine answers stays unfolded", "[ui]")
{
	test::CommandHolds holds; // declared before the app: its engine's command thread waits in hold()
	Project project;
	const test::ReleaseHolds releaseHolds{holds};
	auto& app = project.app;
	app.engine().registerCommand(
		{"test.hold", 1, "Waits for the test to release it.", engine::CommandInfo{}.parameters, Json::object(), false},
		[&holds](engine::CommandContext&) { return holds.hold(); });
	engine::Client other(app.engine(), "other");
	const uint64_t first = project.add("folder", "First").track;
	const uint64_t second = project.add("folder", "Second").track;
	project.rows(2);
	const auto folded = [&]
	{ return Ids{project.list.folded(first) ? 1U : 0U, project.list.folded(second) ? 1U : 0U}; };
	const auto inProject = [&] { return app.call("trackLayout.get").at("folded").get<Ids>(); };
	// What the list shows after each of the engine's events, which it hears of before this does.
	std::vector<Ids> shown;
	const auto subscription = app.appUi().binding().on(
		"trackLayout.changed", [&](const engine::Event& /*event*/) { shown.push_back(folded()); });

	other.send("test.hold");
	REQUIRE(holds.waitEntered(1));
	project.list.setFolded(first, true);
	project.list.setFolded(first, false);
	project.list.setFolded(second, true);
	holds.release(1);
	project.settle();
	CHECK(shown == std::vector<Ids>{{0, 1}, {0, 1}, {0, 1}});
	CHECK(folded() == Ids{0, 1});
	CHECK(inProject() == Ids{second});

	// Another client's change after the list's own arrives.
	shown.clear();
	other.send("test.hold");
	REQUIRE(holds.waitEntered(2));
	project.list.setFolded(second, false);
	other.send("trackLayout.set", {{"folded", {first}}});
	holds.release(2);
	REQUIRE(app.waitUntil([&] { return shown.size() == 2; }));
	CHECK(folded() == Ids{1, 0});

	// One that the engine refuses, as another client removed a folder of it, leaves what the project has.
	project.list.setFolded(second, true);
	project.settle();
	other.send("test.hold");
	REQUIRE(holds.waitEntered(3));
	other.send("track.remove", {{"track", second}});
	project.list.setFolded(first, false);
	holds.release(3);
	project.settle();
	CHECK(project.list.folded(first));
	CHECK(inProject() == Ids{first});
}

TEST_CASE("the track selection follows the selected events while the setting is on", "[ui]")
{
	Project project;
	auto& app = project.app;
	const Added a = project.add("midi", "A");
	const Added b = project.add("midi", "B");
	const Added c = project.add("midi", "C");
	const auto part = [&](const Added& track)
	{
		return app
			.call("midiPart.add", {{"track", track.track}, {"position", 0}, {"length", 16 * time::g_ticksPerQuarter}})
			.at("part")
			.at("id")
			.get<uint64_t>();
	};
	const uint64_t first = part(a);
	const uint64_t second = part(b);
	project.rows(3);
	REQUIRE(app.waitUntil([&] { return project.display.project().at("midiParts").size() == 2; }));
	app.shell().step(std::chrono::milliseconds(0));
	const Json lanes = project.elements("event-lanes.events").at(0).at("box");
	// Clicks the part on the track's lane, near its start.
	const auto clickPart = [&](int lane, const std::vector<std::string>& modifiers, int count = 1)
	{
		app.ui().click(std::nullopt,
			{"", 0,
				ui::Point{lanes.at("x").get<int>() + 12,
					lanes.at("y").get<int>() + static_cast<int>(ui::g_trackHeight * (lane + 0.5))}},
			ui::MouseButton::Left, count, modifiers);
		app.shell().step(std::chrono::milliseconds(0));
	};
	// Off by default.
	project.list.select({a.track});
	clickPart(1, {});
	REQUIRE(project.display.selection() == Ids{second});
	CHECK(project.selection() == Ids{a.track});

	app.call("settings.set", {{"key", "ui.trackSelectionFollowsEvents"}, {"value", true}});
	project.settle();
	clickPart(0, {});
	REQUIRE(project.display.selection() == Ids{first});
	CHECK(project.selection() == Ids{a.track});
	clickPart(1, {});
	CHECK(project.selection() == Ids{b.track});
	CHECK(project.display.selection() == Ids{second});
	REQUIRE(app.waitUntil([&] { return project.inspected() == "B"; }));
	clickPart(0, {"shift"});
	CHECK(project.selection() == Ids{a.track, b.track});
	CHECK(project.display.selection() == Ids{first, second});
	// Deselecting the events keeps the tracks.
	project.display.select({});
	app.shell().step(std::chrono::milliseconds(0));
	CHECK(project.selection() == Ids{a.track, b.track});

	// A part that a double click adds is selected before the display's project has it.
	project.select({a.track});
	clickPart(2, {}, 2);
	REQUIRE(app.waitUntil([&] { return project.selection() == Ids{c.track}; }));
	REQUIRE(app.waitUntil([&] { return project.inspected() == "C"; }));
	project.settle();
	const Ids added = project.display.selection();
	REQUIRE(added.size() == 1);
	// A click on an event that is already selected selects its track again.
	project.select({a.track});
	CHECK(project.selection() == Ids{a.track});
	clickPart(2, {});
	CHECK(project.display.selection() == added);
	CHECK(project.selection() == Ids{c.track});

	// The follow waits for the project that has the part; tracks selected meanwhile win.
	const auto shown = [&](size_t parts)
	{
		REQUIRE(app.waitUntil([&] { return project.display.project().at("midiParts").size() == parts; }));
		project.settle();
	};
	project.display.select({part(b)});
	shown(4);
	CHECK(project.selection() == Ids{b.track});
	project.display.select({part(c)});
	app.shell().step(std::chrono::milliseconds(0));
	project.list.select({a.track});
	shown(5);
	CHECK(project.selection() == Ids{a.track});
}
